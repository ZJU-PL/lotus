//===-- Verification/Sifa/PropertyChecker.cpp -----------------------------===//
//
// Assertion and runtime/memory-safety property checker for Sifa.
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/PropertyChecker.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/CallGraph.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/BackwardTransfer.h"
#include "Verification/Sifa/Domain/Core/CompoundDomain.h"
#include "Verification/Sifa/Domain/Core/MemoryValueDomain.h"
#include "Verification/Sifa/Domain/Core/PartitioningDomain.h"
#include "Verification/Sifa/Domain/Core/ProductDomain.h"
#include "Verification/Sifa/Domain/Core/ReducedProductDomain.h"
#include "Verification/Sifa/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Sifa/Domain/Numeric/GaugeDomain.h"
#include "Verification/Sifa/Domain/Numeric/IntervalDomain.h"
#include "Verification/Sifa/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Sifa/Domain/Numeric/OctagonDomain.h"
#include "Verification/Sifa/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Sifa/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Sifa/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Sifa/Domain/Symbolic/EqDomain.h"
#include "Verification/Sifa/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Sifa/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Sifa/Domain/Symbolic/NonZeroDomain.h"
#include "Verification/Sifa/Domain/Symbolic/SignDomain.h"
#include "Verification/Sifa/Domain/Symbolic/TermNumericDomain.h"
#include "Verification/Sifa/Domain/Symbolic/UninitializedDomain.h"
#include "Verification/Sifa/Fluid/NeverFluid.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/MemorySafetyTracker.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Interpreter/IcfgInterpreter.h"
#include "Verification/Sifa/Interpreter/NoOpEnterCallRegistrar.h"
#include "Verification/Sifa/Interpreter/WtoInterpreter.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Storage/MapBasedStorage.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"
#include "Verification/Sifa/Summarizers/LoopThresholds.h"
#include "Verification/Sifa/SymAbs/SymAbsCallSummarizer.h"
#include "Verification/Sifa/SymAbs/SifaSymAbsDomain.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/ConcreteState.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/Fragment.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Foundation/InstructionSemantics.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ConstantRange.h"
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
#include "llvm/Support/Error.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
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

using symabs_ai::getDirectCalledFunction;

bool isErrorTrapCall(const llvm::CallBase &CB) {
  const llvm::Function *callee = getDirectCalledFunction(CB);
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
  const bool wantExtraMemory =
      wantsProp(properties, PropertyKind::UseAfterFree) ||
      wantsProp(properties, PropertyKind::DoubleFree) ||
      wantsProp(properties, PropertyKind::UninitializedRead) ||
      wantsProp(properties, PropertyKind::PointerAlignment);
  const bool wantDoubleFree =
      wantsProp(properties, PropertyKind::DoubleFree);
  const bool wantPtrCompare =
      wantsProp(properties, PropertyKind::PointerCompare);
  const bool wantUnsignedOverflow =
      wantsProp(properties, PropertyKind::UnsignedIntOverflow);

  for (const llvm::Instruction &I : BB) {
    if (llvm::isa<llvm::PHINode>(&I))
      continue;
    if (wantAssert) {
      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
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
    if (wantExtraMemory &&
        (llvm::isa<llvm::LoadInst>(&I) || llvm::isa<llvm::StoreInst>(&I) ||
         llvm::isa<llvm::AtomicRMWInst>(&I) ||
         llvm::isa<llvm::AtomicCmpXchgInst>(&I) ||
         llvm::isa<llvm::AllocaInst>(&I) ||
         llvm::isa<llvm::AnyMemIntrinsic>(&I)))
      return true;
    if (wantPtrCompare) {
      if (const auto *IC = llvm::dyn_cast<llvm::ICmpInst>(&I))
        if (IC->getOperand(0)->getType()->isPointerTy() && IC->isRelational())
          return true;
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I))
        if (BO->getOpcode() == llvm::Instruction::Sub &&
            llvm::isa<llvm::PtrToIntInst>(BO->getOperand(0)) &&
            llvm::isa<llvm::PtrToIntInst>(BO->getOperand(1)))
          return true;
    }
    if (wantUnsignedOverflow) {
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I))
        if (BO->getOpcode() == llvm::Instruction::Add ||
            BO->getOpcode() == llvm::Instruction::Sub ||
            BO->getOpcode() == llvm::Instruction::Mul)
          return true;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      const auto kind = symabs_ai::classifyLibcMemoryOp(*CB);
      if (kind == symabs_ai::LibcMemoryOpKind::Free) {
        if (wantBof || wantDoubleFree)
          return true;
      } else if (kind != symabs_ai::LibcMemoryOpKind::None &&
                 kind != symabs_ai::LibcMemoryOpKind::Realloc &&
                 (wantNull || wantBof || wantExtraMemory)) {
        return true;
      } else if (wantNull && !CB->isInlineAsm() && CB->getCalledOperand() &&
                 !getDirectCalledFunction(*CB)) {
        return true;
      }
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

struct ReachableFunctions {
  std::vector<const llvm::Function *> all;
  std::vector<const llvm::Function *> indirectEntries;
};

ReachableFunctions gatherReachableDefinedFunctions(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const symabs_ai::HeapRegionOracle *oracle = nullptr) {
  ReachableFunctions out;
  std::unordered_set<const llvm::Function *> visited;
  std::deque<const llvm::Function *> queue;
  for (const llvm::Function *F : entries) {
    if (F && !F->isDeclaration() && !F->empty() && visited.insert(F).second) {
      queue.push_back(F);
      out.all.push_back(F);
    }
  }
  bool sawUnknownIndirect = false;
  auto exploreQueue = [&]() {
    while (!queue.empty()) {
      const llvm::Function *cur = queue.front();
      queue.pop_front();
      for (const llvm::BasicBlock &BB : *cur) {
        for (const llvm::Instruction &I : BB) {
          const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
          if (!CB)
            continue;
          const llvm::Function *directCallee = CB->getCalledFunction();
          if (directCallee) {
            if (!directCallee->isDeclaration() && !directCallee->empty() &&
                visited.insert(directCallee).second) {
              queue.push_back(directCallee);
              out.all.push_back(directCallee);
            }
            continue;
          }
          if (CB->isInlineAsm())
            continue;
          if (const llvm::Function *castCallee = getDirectCalledFunction(*CB)) {
            // Bitcast direct calls are not followed by CallGraph::buildCalls;
            // seed them as top-initialized indirect entries so they are still
            // analyzed soundly.
            if (!castCallee->isDeclaration() && !castCallee->empty() &&
                visited.insert(castCallee).second) {
              out.indirectEntries.push_back(castCallee);
              out.all.push_back(castCallee);
              queue.push_back(castCallee);
            }
          } else if (oracle) {
            const symabs_ai::ResolvedCallTargets rct =
                oracle->resolveCallTargets(*CB);
            if (rct.isClosed) {
              for (const llvm::Function *tgt : rct.targets) {
                if (tgt && !tgt->isDeclaration() && !tgt->empty() &&
                    visited.insert(tgt).second) {
                  out.indirectEntries.push_back(tgt);
                  out.all.push_back(tgt);
                  queue.push_back(tgt);
                }
              }
            } else {
              sawUnknownIndirect = true;
            }
          } else {
            sawUnknownIndirect = true;
          }
        }
      }
    }
  };

  exploreQueue();
  if (sawUnknownIndirect) {
    if (!M.isMaterialized()) {
      if (llvm::Error err = const_cast<llvm::Module &>(M).materializeAll()) {
        llvm::consumeError(std::move(err));
        return out;
      }
    }
    for (const llvm::Function &F : M) {
      if (F.isDeclaration() || F.empty())
        continue;
      if (F.hasAddressTaken() && visited.insert(&F).second) {
        out.indirectEntries.push_back(&F);
        out.all.push_back(&F);
        queue.push_back(&F);
      }
    }
    exploreQueue();
  }
  return out;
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
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return IntervalDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv =
        IntervalDomain::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
  }
};

template <> struct NativeQueryTraits<OctagonDomain> {
  using State = OctagonState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return OctagonDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return OctagonDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    return OctagonDomain::queryPtrRemainingBytes(s, v, oracle);
  }
};

template <> struct NativeQueryTraits<WrappedIntervalDomain> {
  using State = WrappedIntervalState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return WrappedIntervalDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return WrappedIntervalDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv =
        WrappedIntervalDomain::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
  }
};

template <> struct NativeQueryTraits<CongruenceDomain> {
  using State = CongruenceState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return CongruenceDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return CongruenceDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
    return Interval::top();
  }
};

template <> struct NativeQueryTraits<GaugeDomain> {
  using State = GaugeState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return GaugeDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return GaugeDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv = GaugeDomain::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
  }
};

template <typename NumDomainT>
struct NativeQueryTraits<ReducedNumericCongruenceDomain<NumDomainT>> {
  using Dom = ReducedNumericCongruenceDomain<NumDomainT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    Interval nIv = NativeQueryTraits<NumDomainT>::queryInterval(s.first, v);
    Congruence c = CongruenceDomain::queryCongruence(s.second, v);
    return c.refineInterval(nIv);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return PointerAbstractValue::bottom();
    return NativeQueryTraits<NumDomainT>::queryPointer(s.first, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<NumDomainT>::queryPtrRemainingBytes(s.first, v,
                                                                 oracle);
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
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    const Interval iv = queryInterval(s, v);
    if (iv.isPoint() && iv.lo && *iv.lo == 0 && v &&
        v->getType()->isPointerTy() &&
        v->getType()->getPointerAddressSpace() == 0)
      return PointerAbstractValue::nullPtr();
    return PointerAbstractValue::top();
  }
  static Interval
  queryPtrRemainingBytes(const State &, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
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
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    const Interval iv = queryInterval(s, v);
    if (iv.isPoint() && iv.lo && *iv.lo == 0 && v &&
        v->getType()->isPointerTy() &&
        v->getType()->getPointerAddressSpace() == 0)
      return PointerAbstractValue::nullPtr();
    return PointerAbstractValue::top();
  }
  static Interval
  queryPtrRemainingBytes(const State &, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
    return Interval::top();
  }
};

template <typename TraitsT, typename = void>
struct HasNativeQueryZeroFact : std::false_type {};

template <typename TraitsT>
struct HasNativeQueryZeroFact<
    TraitsT, std::void_t<decltype(TraitsT::queryZeroFact(
                 std::declval<const typename TraitsT::State &>(),
                 std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename BaseDomainT>
NonZeroFact queryNativeZeroFact(const typename BaseDomainT::State &state,
                                const llvm::Value *v) {
  using Traits = NativeQueryTraits<BaseDomainT>;
  if constexpr (HasNativeQueryZeroFact<Traits>::value) {
    return Traits::queryZeroFact(state, v);
  } else {
    (void)state;
    (void)v;
    return NonZeroFact::Top;
  }
}

template <> struct NativeQueryTraits<SplitWrappedIntervalDomain> {
  using State = SplitWrappedIntervalState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return SplitWrappedIntervalDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return SplitWrappedIntervalDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv =
        SplitWrappedIntervalDomain::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom() || !v || !v->getType()->isIntegerTy())
      return NonZeroFact::Top;
    const SplitWrappedInterval sw =
        SplitWrappedIntervalDomain::querySplitWrapped(s, v);
    if (sw.isBottom())
      return NonZeroFact::Top;
    if (sw.isSingleton() && sw.singletonBits() == 0)
      return NonZeroFact::Zero;
    if (!sw.containsZero())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <> struct NativeQueryTraits<KnownBitsDomain> {
  using State = KnownBitsState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return KnownBitsDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *,
               const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    return PointerAbstractValue::top();
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return Interval::bottom();
    return Interval::top();
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom() || !v || !v->getType()->isIntegerTy())
      return NonZeroFact::Top;
    const KnownBitsValue kb = KnownBitsDomain::queryKnownBits(s, v);
    if (kb.isBottom())
      return NonZeroFact::Top;
    if (kb.isZero())
      return NonZeroFact::Zero;
    if (kb.isNonZero())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <> struct NativeQueryTraits<ReducedSplitWrappedKnownBitsDomain> {
  using State = ReducedSplitWrappedKnownBitsState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return ReducedSplitWrappedKnownBitsDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return ReducedSplitWrappedKnownBitsDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv =
        ReducedSplitWrappedKnownBitsDomain::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return NonZeroFact::Top;
    const NonZeroFact swNz =
        NativeQueryTraits<SplitWrappedIntervalDomain>::queryZeroFact(
            s.splitWrapped, v);
    if (swNz != NonZeroFact::Top)
      return swNz;
    return NativeQueryTraits<KnownBitsDomain>::queryZeroFact(s.knownBits, v);
  }
};

template <> struct NativeQueryTraits<PackedOctagonDomain> {
  using State = PackedOctagonState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return PackedOctagonDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return PackedOctagonDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    return PackedOctagonDomain::queryPtrRemainingBytes(s, v, oracle);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom() || s.hasAnyNegativeSelfLoop() || !v)
      return NonZeroFact::Top;
    if (v->getType()->isPointerTy()) {
      const PointerAbstractValue pv =
          PackedOctagonDomain::queryPointer(s, v, nullptr);
      if (pv.isBottom())
        return NonZeroFact::Top;
      if (pv.isDefinitelyNull())
        return NonZeroFact::Zero;
      if (pv.isDefinitelyNonNull())
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    }
    const Interval iv = PackedOctagonDomain::queryInterval(s, v);
    if (iv.isBottom())
      return NonZeroFact::Top;
    if (iv.isPoint() && iv.lo && *iv.lo == 0)
      return NonZeroFact::Zero;
    if (!iv.containsZero())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <> struct NativeQueryTraits<SignDomain> {
  using State = SignState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    return SignDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    if (v && v->getType()->isPointerTy() &&
        v->getType()->getPointerAddressSpace() == 0) {
      const SignValue sv = SignDomain::querySign(s, v);
      if (sv.isBottom())
        return PointerAbstractValue::bottom();
      if (sv.isDefinitelyZero())
        return PointerAbstractValue::nullPtr();
      if (sv.isDefinitelyNonZero()) {
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = false;
        return pv;
      }
    }
    return PointerAbstractValue::top();
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return Interval::bottom();
    return Interval::top();
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom() || !v)
      return NonZeroFact::Top;
    const SignValue sv = SignDomain::querySign(s, v);
    if (sv.isBottom())
      return NonZeroFact::Top;
    if (sv.isDefinitelyZero())
      return NonZeroFact::Zero;
    if (sv.isDefinitelyNonZero())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <> struct NativeQueryTraits<ReducedSignExplicitValueDomain> {
  using State = ReducedSignExplicitValueState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    if (const auto c = ExplicitValueDomain::queryConstant(s.explicitVal, v))
      return Interval::point(*c);
    return ReducedSignExplicitValueDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    if (v && v->getType()->isPointerTy() &&
        v->getType()->getPointerAddressSpace() == 0) {
      const SignValue sv = ReducedSignExplicitValueDomain::querySign(s, v);
      if (sv.isBottom())
        return PointerAbstractValue::bottom();
      if (sv.isDefinitelyZero())
        return PointerAbstractValue::nullPtr();
      if (sv.isDefinitelyNonZero()) {
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = false;
        return pv;
      }
      const Interval iv = queryInterval(s, v);
      if (iv.isPoint() && iv.lo && *iv.lo == 0)
        return PointerAbstractValue::nullPtr();
    }
    return PointerAbstractValue::top();
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return Interval::bottom();
    return Interval::top();
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom() || !v)
      return NonZeroFact::Top;
    const SignValue sv = ReducedSignExplicitValueDomain::querySign(s, v);
    if (sv.isBottom())
      return NonZeroFact::Top;
    if (sv.isDefinitelyZero())
      return NonZeroFact::Zero;
    if (sv.isDefinitelyNonZero())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <typename D1, typename D2, typename Policy>
struct NativeQueryTraits<ReducedDomainProduct<Transition, D1, D2, Policy>> {
  using Dom = ReducedDomainProduct<Transition, D1, D2, Policy>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    Interval iv1 = NativeQueryTraits<D1>::queryInterval(s.first, v);
    if (iv1.isBottom())
      return Interval::bottom();
    Interval iv2 = NativeQueryTraits<D2>::queryInterval(s.second, v);
    Interval iv = iv1.intersect(iv2);
    if constexpr (std::is_same_v<D2, CongruenceDomain>) {
      Congruence c = CongruenceDomain::queryCongruence(s.second, v);
      iv = c.refineInterval(iv);
    }
    return iv;
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p1 =
        NativeQueryTraits<D1>::queryPointer(s.first, v, oracle);
    if (p1.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p2 =
        NativeQueryTraits<D2>::queryPointer(s.second, v, oracle);
    return p1.narrow(p2);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    Interval r1 =
        NativeQueryTraits<D1>::queryPtrRemainingBytes(s.first, v, oracle);
    if (r1.isBottom())
      return Interval::bottom();
    Interval r2 =
        NativeQueryTraits<D2>::queryPtrRemainingBytes(s.second, v, oracle);
    return r1.intersect(r2);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return NonZeroFact::Top;
    const NonZeroFact n1 = queryNativeZeroFact<D1>(s.first, v);
    if (n1 != NonZeroFact::Top)
      return n1;
    return queryNativeZeroFact<D2>(s.second, v);
  }
};

template <typename NumDomainT>
struct NativeQueryTraits<TermNumericDomain<NumDomainT>> {
  using Dom = TermNumericDomain<NumDomainT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    return Dom::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p1 =
        NativeQueryTraits<EqDomain>::queryPointer(s.first, v, oracle);
    if (p1.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p2 =
        NativeQueryTraits<NumDomainT>::queryPointer(s.second, v, oracle);
    return p1.narrow(p2);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<NumDomainT>::queryPtrRemainingBytes(s.second, v,
                                                                 oracle);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom() || !v)
      return NonZeroFact::Top;
    const NonZeroFact numNz = queryNativeZeroFact<NumDomainT>(s.second, v);
    if (numNz != NonZeroFact::Top)
      return numNz;
    const llvm::Value *rep = s.first.find(v);
    if (rep && rep != v && rep->getType() == v->getType()) {
      const NonZeroFact repNz = queryNativeZeroFact<NumDomainT>(s.second, rep);
      if (repNz != NonZeroFact::Top)
        return repNz;
    }
    if (auto *intTy = llvm::dyn_cast<llvm::IntegerType>(v->getType())) {
      if (intTy->getBitWidth() > 0 && intTy->getBitWidth() <= 64) {
        const llvm::ConstantInt *zero = llvm::ConstantInt::get(intTy, 0);
        if (s.first.areDefinitelyNotEqual(v, zero))
          return NonZeroFact::NonZero;
      }
    }
    return NonZeroFact::Top;
  }
};

template <typename BaseDomT>
struct NativeQueryTraits<PartitioningDomain<Transition, BaseDomT>> {
  using Dom = PartitioningDomain<Transition, BaseDomT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    Interval acc = Interval::bottom();
    for (const auto &kv : s.partitions()) {
      acc = acc.join(NativeQueryTraits<BaseDomT>::queryInterval(kv.second, v));
      if (acc.isTop())
        return acc;
    }
    return acc;
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue acc = PointerAbstractValue::bottom();
    for (const auto &kv : s.partitions()) {
      acc = acc.join(
          NativeQueryTraits<BaseDomT>::queryPointer(kv.second, v, oracle));
      if (acc.isTop())
        return acc;
    }
    return acc;
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    Interval acc = Interval::bottom();
    for (const auto &kv : s.partitions()) {
      acc = acc.join(NativeQueryTraits<BaseDomT>::queryPtrRemainingBytes(
          kv.second, v, oracle));
      if (acc.isTop())
        return acc;
    }
    return acc;
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return NonZeroFact::Top;
    bool first = true;
    NonZeroFact acc = NonZeroFact::Top;
    for (const auto &kv : s.partitions()) {
      const NonZeroFact partNz = queryNativeZeroFact<BaseDomT>(kv.second, v);
      if (partNz == NonZeroFact::Top)
        return NonZeroFact::Top;
      if (first) {
        acc = partNz;
        first = false;
      } else if (acc != partNz) {
        return NonZeroFact::Top;
      }
    }
    return first ? NonZeroFact::Top : acc;
  }
};

template <typename BaseDomT>
struct NativeQueryTraits<MemoryValueDomain<BaseDomT>> {
  using Dom = MemoryValueDomain<BaseDomT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<BaseDomT>::queryInterval(s.base, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return Dom::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv = Dom::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return NonZeroFact::Top;
    return queryNativeZeroFact<BaseDomT>(s.base, v);
  }
};

template <> struct NativeQueryTraits<UninitializedDomain> {
  using State = UninitializedState;
  static Interval queryInterval(const State &s, const llvm::Value *) {
    return s.isBottom() ? Interval::bottom() : Interval::top();
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *,
               const symabs_ai::HeapRegionOracle *) {
    return s.isBottom() ? PointerAbstractValue::bottom()
                        : PointerAbstractValue::top();
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
    return s.isBottom() ? Interval::bottom() : Interval::top();
  }
};

template <> struct NativeQueryTraits<LifetimeDomain> {
  using State = LifetimeState;
  static Interval queryInterval(const State &s, const llvm::Value *) {
    return s.isBottom() ? Interval::bottom() : Interval::top();
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return LifetimeDomain::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv = LifetimeDomain::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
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

  static PointerAbstractValue
  queryPointer(const ProductState &state, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (state.second.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue pv =
        NativeQueryTraits<BaseDomainT>::queryPointer(state.first, v, oracle);
    if (pv.isBottom())
      return PointerAbstractValue::bottom();
    const NonZeroFact nzf = NonZeroDomain::queryFact(state.second, v);
    if (nzf == NonZeroFact::Zero) {
      if (pv.isDefinitelyNonNull())
        return PointerAbstractValue::bottom();
      return PointerAbstractValue::nullPtr();
    }
    if (nzf == NonZeroFact::NonZero) {
      if (pv.isDefinitelyNull())
        return PointerAbstractValue::bottom();
      pv.mayBeNull = false;
    }
    return pv;
  }

  static Interval
  queryPtrRemainingBytes(const ProductState &state, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (state.second.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<BaseDomainT>::queryPtrRemainingBytes(state.first, v,
                                                                  oracle);
  }

  static NonZeroFact queryZeroFact(const ProductState &state,
                                   const llvm::Value *v) {
    const NonZeroFact nzf = NonZeroDomain::queryFact(state.second, v);
    if (nzf != NonZeroFact::Top)
      return nzf;
    const NonZeroFact baseNzf =
        queryNativeZeroFact<BaseDomainT>(state.first, v);
    if (baseNzf != NonZeroFact::Top)
      return baseNzf;
    const Interval iv =
        NativeQueryTraits<BaseDomainT>::queryInterval(state.first, v);
    if (iv.isBottom())
      return NonZeroFact::Top;
    if (iv.isPoint() && iv.lo && *iv.lo == 0)
      return NonZeroFact::Zero;
    if (!iv.containsZero() && (iv.lo || iv.hi))
      return NonZeroFact::NonZero;
    if (v && v->getType()->isPointerTy()) {
      const PointerAbstractValue pv =
          NativeQueryTraits<BaseDomainT>::queryPointer(state.first, v, nullptr);
      if (pv.isDefinitelyNull())
        return NonZeroFact::Zero;
      if (pv.isDefinitelyNonNull())
        return NonZeroFact::NonZero;
    }
    return NonZeroFact::Top;
  }

  static bool isDefinitelyNonZeroInt(const ProductState &state,
                                     const llvm::Value *v, unsigned bw) {
    if (NonZeroDomain::queryFact(state.second, v) == NonZeroFact::NonZero)
      return true;
    if (queryNativeZeroFact<BaseDomainT>(state.first, v) ==
        NonZeroFact::NonZero)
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
    if (queryNativeZeroFact<BaseDomainT>(state.first, v) == NonZeroFact::Zero)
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
        auto nonNegBoundsForValue = [&](const llvm::Value *v)
            -> std::optional<Bounds128> {
          if (!v || !v->getType()->isIntegerTy() ||
              v->getType()->getIntegerBitWidth() > 64) {
            return std::nullopt;
          }
          if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
            return Bounds128::point(static_cast<__int128>(CI->getZExtValue()));
          }
          const unsigned bw = v->getType()->getIntegerBitWidth();
          const Interval iv =
              CombinedQuery<BaseDomainT>::queryInterval(state, v);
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

bool isAliasAnalysisEnabled(llvm::StringRef spec) {
  llvm::StringRef v = spec.trim();
  return !v.equals_insensitive("off") && !v.equals_insensitive("none") &&
         !v.equals_insensitive("false");
}

void seedBaseEntryGlobals(
    IntervalState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Interval::point(eg.value.intVal.getSExtValue()));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key, IntervalDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void seedBaseEntryGlobals(
    OctagonState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Interval::point(eg.value.intVal.getSExtValue()));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key, OctagonDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void seedBaseEntryGlobals(
    ExplicitValueState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, ExplicitValue::constant(eg.value.intVal.getSExtValue()));
    }
  }
}

void seedBaseEntryGlobals(
    EqState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.valueType && eg.valueType->isIntegerTy() && eg.intBits >= 1 &&
        eg.intBits <= 64) {
      llvm::Value *c = llvm::ConstantInt::get(
          llvm::cast<llvm::IntegerType>(eg.valueType), eg.value.intVal);
      st.setRegionMemory(eg.key, c);
    } else if (eg.isPointer && eg.valueType && eg.valueType->isPointerTy()) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.setRegionMemory(
            eg.key, llvm::ConstantPointerNull::get(
                        llvm::cast<llvm::PointerType>(eg.valueType)));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget) {
        st.setRegionMemory(eg.key, eg.value.ptrTarget);
      }
    }
  }
}

void seedBaseEntryGlobals(
    WrappedIntervalState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Interval::point(eg.value.intVal.getSExtValue()));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key,
            WrappedIntervalDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void seedBaseEntryGlobals(
    CongruenceState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Congruence::constant(eg.value.intVal.getSExtValue()));
    }
  }
}

void seedBaseEntryGlobals(
    GaugeState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Interval::point(eg.value.intVal.getSExtValue()));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key, GaugeDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void seedBaseEntryGlobals(
    SplitWrappedIntervalState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key,
          SplitWrappedInterval::point(eg.value.intVal.getZExtValue(),
                                      eg.intBits));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key,
                                       SplitWrappedInterval::point(0, 64));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key, SplitWrappedIntervalDomain::queryPointer(
                        st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void seedBaseEntryGlobals(
    KnownBitsState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(eg.key,
                                     KnownBitsValue::constant(eg.value.intVal));
    }
  }
}

void seedBaseEntryGlobals(
    ReducedSplitWrappedKnownBitsState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  seedBaseEntryGlobals(st.splitWrapped, inits, oracle);
  seedBaseEntryGlobals(st.knownBits, inits, oracle);
}

void seedBaseEntryGlobals(
    PackedOctagonState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Interval::point(eg.value.intVal.getSExtValue()));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key,
            PackedOctagonDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void seedBaseEntryGlobals(
    SignState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(eg.key,
                                     SignValue::fromAPInt(eg.value.intVal));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.regionMemory().strongUpdate(eg.key, SignValue::eqz());
      } else if (eg.value.kind ==
                 symabs_ai::ConstantScalarInit::Kind::Pointer) {
        st.regionMemory().strongUpdate(eg.key, SignValue::nez());
      }
    }
  }
}

void seedBaseEntryGlobals(
    ReducedSignExplicitValueState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  seedBaseEntryGlobals(st.sign, inits, oracle);
  seedBaseEntryGlobals(st.explicitVal, inits, oracle);
}

template <typename S1, typename S2>
void seedBaseEntryGlobals(
    std::pair<S1, S2> &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  seedBaseEntryGlobals(st.first, inits, oracle);
  seedBaseEntryGlobals(st.second, inits, oracle);
}

template <typename BaseState>
void seedBaseEntryGlobals(
    PartitioningState<BaseState> &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (auto &kv : st.partitions())
    seedBaseEntryGlobals(kv.second, inits, oracle);
}

template <typename BaseState>
void seedBaseEntryGlobals(
    MemoryValueState<BaseState> &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  seedBaseEntryGlobals(st.base, inits, oracle);
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.intervalMemory.strongUpdate(
          eg.key, Interval::point(eg.value.intVal.getSExtValue()));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerMemory.strongUpdate(eg.key, PointerAbstractValue::nullPtr());
        st.intervalMemory.strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        if constexpr (std::is_same_v<BaseState, PackedOctagonState>) {
          st.pointerMemory.strongUpdate(
              eg.key, MemoryValueDomain<PackedOctagonDomain>::queryPointer(
                          st, eg.value.ptrTarget, oracle));
        }
      }
    }
  }
}

void seedBaseEntryGlobals(
    UninitializedState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (eg.key.isValid() && eg.key.offset >= 0 && eg.key.size > 0) {
      st.memory().writeRange(eg.key.regionId, eg.key.offset, eg.key.size,
                             UninitializedValue::initialized(),
                             /*mustAlias=*/true);
    }
  }
}

void seedBaseEntryGlobals(
    LifetimeState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (eg.key.isValid())
      st.setRegionLifetime(eg.key.regionId, LifetimeValue::allocated());
  }
}

template <typename D, typename = void>
struct HasAssumeConditionMethod : std::false_type {};
template <typename D>
struct HasAssumeConditionMethod<
    D, std::void_t<decltype(std::declval<const D &>().assumeCondition(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename DomainT>
typename DomainT::State assumeConditionIfSupported(const DomainT &dom,
                                                   const typename DomainT::State &s,
                                                   const llvm::Value *cond,
                                                   bool truthy) {
  if constexpr (HasAssumeConditionMethod<DomainT>::value) {
    return dom.assumeCondition(s, cond, truthy);
  } else {
    (void)dom;
    (void)cond;
    (void)truthy;
    return s;
  }
}

//===----------------------------------------------------------------------===//
// Forward-Backward Warning Refinement (BackwardTransfer)
//===----------------------------------------------------------------------===//

template <typename DomainT> struct IsBackwardRefinableBase : std::false_type {};
template <> struct IsBackwardRefinableBase<IntervalDomain> : std::true_type {};
template <>
struct IsBackwardRefinableBase<WrappedIntervalDomain> : std::true_type {};
template <>
struct IsBackwardRefinableBase<SplitWrappedIntervalDomain> : std::true_type {};
template <> struct IsBackwardRefinableBase<KnownBitsDomain> : std::true_type {};
template <>
struct IsBackwardRefinableBase<CongruenceDomain> : std::true_type {};
template <> struct IsBackwardRefinableBase<OctagonDomain> : std::true_type {};

template <typename DomainT>
void refineVarZeroForBackward(typename DomainT::State &state,
                              const llvm::Value *v, unsigned bw) {
  if (!v || bw == 0 || bw > 64)
    return;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
    if (!CI->isZero())
      state.setBottom(true);
    return;
  }
  if constexpr (std::is_same_v<DomainT, IntervalDomain> ||
                std::is_same_v<DomainT, OctagonDomain>) {
    DomainT::refineInterval(state, v, Interval::point(0));
  } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
    SplitWrappedIntervalDomain::refineSplitWrapped(
        state, v, SplitWrappedInterval::point(0, bw));
  } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
    const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
    const WrappedInterval met = cur.meet(WrappedInterval::point(0, bw));
    if (met.isBottom())
      state.setBottom(true);
    else if (!llvm::isa<llvm::Constant>(v))
      state.set(v, met);
  } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
    KnownBitsDomain::refineKnownBits(
        state, v, KnownBitsValue::constant(llvm::APInt(bw, 0)));
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    const Congruence cur = CongruenceDomain::queryCongruence(state, v);
    const Congruence met = cur.meet(Congruence::constant(0));
    if (met.isBottom())
      state.setBottom(true);
    else if (!llvm::isa<llvm::Constant>(v))
      state.set(v, met);
  }
}

template <typename DomainT>
void refineVarShiftNegForBackward(typename DomainT::State &state,
                                  const llvm::Value *v, unsigned bw) {
  if (!v || bw == 0 || bw > 64)
    return;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
    const bool neg = (bw == 1) ? !CI->isZero() : (CI->getSExtValue() < 0);
    if (!neg)
      state.setBottom(true);
    return;
  }
  if constexpr (std::is_same_v<DomainT, IntervalDomain> ||
                std::is_same_v<DomainT, OctagonDomain>) {
    DomainT::refineInterval(state, v, Interval{std::nullopt, int64_t{-1}, false});
  } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
    const SplitWrappedInterval negSW =
        (bw == 1) ? SplitWrappedInterval::point(1, 1)
                  : SplitWrappedInterval::fromSignedRange(
                        SplitWrappedInterval::minSigned(bw), -1, bw);
    SplitWrappedIntervalDomain::refineSplitWrapped(state, v, negSW);
  } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
    const WrappedInterval negWI =
        (bw == 1)
            ? WrappedInterval::point(1, 1)
            : WrappedInterval::makeRange(uint64_t{1} << (bw - 1),
                                         WrappedInterval::maskForWidth(bw), bw);
    const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
    const WrappedInterval met = cur.meet(negWI);
    if (met.isBottom())
      state.setBottom(true);
    else if (!llvm::isa<llvm::Constant>(v))
      state.set(v, met);
  } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
    if (bw == 1) {
      KnownBitsDomain::refineKnownBits(
          state, v, KnownBitsValue::constant(llvm::APInt(1, 1)));
    } else {
      llvm::KnownBits kb(bw);
      kb.One.setSignBit();
      KnownBitsDomain::refineKnownBits(
          state, v, KnownBitsValue::fromKnownBits(std::move(kb)));
    }
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    if (bw == 1) {
      const Congruence cur = CongruenceDomain::queryCongruence(state, v);
      const Congruence met = cur.meet(Congruence::constant(1));
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    }
  }
}

template <typename DomainT>
void refineVarShiftGeBwForBackward(typename DomainT::State &state,
                                   const llvm::Value *v, unsigned bw) {
  if (!v || bw == 0 || bw > 64)
    return;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
    const int64_t sval =
        (bw == 1) ? static_cast<int64_t>(CI->getZExtValue()) : CI->getSExtValue();
    if (sval < static_cast<int64_t>(bw))
      state.setBottom(true);
    return;
  }
  if constexpr (std::is_same_v<DomainT, IntervalDomain> ||
                std::is_same_v<DomainT, OctagonDomain>) {
    DomainT::refineInterval(
        state, v, Interval{static_cast<int64_t>(bw), std::nullopt, false});
  } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
    if (bw == 1) {
      SplitWrappedIntervalDomain::refineSplitWrapped(
          state, v, SplitWrappedInterval::point(1, 1));
    } else if (bw == 2) {
      // All invalid i2 shift amounts ({2, 3}) are negative in signed i2 and
      // already covered by the `< 0` disjunct.
      state.setBottom(true);
    } else {
      const SplitWrappedInterval geSW = SplitWrappedInterval::fromSignedRange(
          static_cast<int64_t>(bw), SplitWrappedInterval::maxSigned(bw), bw);
      SplitWrappedIntervalDomain::refineSplitWrapped(state, v, geSW);
    }
  } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
    if (bw == 1) {
      const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
      const WrappedInterval met = cur.meet(WrappedInterval::point(1, 1));
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    } else if (bw == 2) {
      state.setBottom(true);
    } else {
      const WrappedInterval geWI = WrappedInterval::makeRange(
          static_cast<uint64_t>(bw), (uint64_t{1} << (bw - 1)) - 1, bw);
      const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
      const WrappedInterval met = cur.meet(geWI);
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    }
  } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
    if (bw == 1) {
      KnownBitsDomain::refineKnownBits(
          state, v, KnownBitsValue::constant(llvm::APInt(1, 1)));
    } else if (bw == 2) {
      state.setBottom(true);
    } else {
      const llvm::ConstantRange cr(llvm::APInt(bw, bw),
                                   llvm::APInt::getSignedMinValue(bw));
      KnownBitsDomain::refineKnownBits(state, v,
                                       KnownBitsValue::fromConstantRange(cr));
    }
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    if (bw == 1) {
      const Congruence cur = CongruenceDomain::queryCongruence(state, v);
      const Congruence met = cur.meet(Congruence::constant(1));
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    }
  }
}

template <typename DomainT>
std::optional<std::vector<typename DomainT::State>>
buildViolatingPostStates(const DomainT &dom,
                         const typename DomainT::State &preCheckState,
                         const llvm::Instruction &checkInst,
                         PropertyKind kind) {
  using State = typename DomainT::State;
  if (dom.isBottom(preCheckState))
    return std::vector<State>{};

  if (kind == PropertyKind::DivisionByZero) {
    if (checkInst.getNumOperands() < 2)
      return std::nullopt;
    const llvm::Value *divisor = checkInst.getOperand(1);
    if (!divisor || !divisor->getType()->isIntegerTy())
      return std::nullopt;
    const unsigned bw = divisor->getType()->getIntegerBitWidth();
    if (bw == 0 || bw > 64)
      return std::nullopt;
    State bad = preCheckState;
    refineVarZeroForBackward<DomainT>(bad, divisor, bw);
    return std::vector<State>{std::move(bad)};
  }

  if (kind == PropertyKind::Assertion) {
    const auto *CB = llvm::dyn_cast<llvm::CallBase>(&checkInst);
    if (!CB || CB->arg_size() < 1)
      return std::nullopt;
    const llvm::Function *callee = getDirectCalledFunction(*CB);
    if (!callee || !isPredicateAssertName(callee->getName()))
      return std::nullopt;
    const llvm::Value *cond = CB->getArgOperand(0);
    if (!cond || !cond->getType()->isIntegerTy())
      return std::nullopt;
    const unsigned bw = cond->getType()->getIntegerBitWidth();
    if (bw == 0 || bw > 64)
      return std::nullopt;
    State bad = dom.assumeCondition(preCheckState, cond, false);
    if (!dom.isBottom(bad))
      refineVarZeroForBackward<DomainT>(bad, cond, bw);
    return std::vector<State>{std::move(bad)};
  }

  if (kind == PropertyKind::ShiftOutOfBounds) {
    if (checkInst.getNumOperands() < 2)
      return std::nullopt;
    const llvm::Value *amt = checkInst.getOperand(1);
    if (!amt || !amt->getType()->isIntegerTy())
      return std::nullopt;
    const unsigned bw = amt->getType()->getIntegerBitWidth();
    if (bw == 0 || bw > 64)
      return std::nullopt;
    State badNeg = preCheckState;
    refineVarShiftNegForBackward<DomainT>(badNeg, amt, bw);
    State badGeBw = preCheckState;
    refineVarShiftGeBwForBackward<DomainT>(badGeBw, amt, bw);
    return std::vector<State>{std::move(badNeg), std::move(badGeBw)};
  }

  return std::nullopt;
}

template <typename DomainT, typename LookupPredFn>
bool tryRefuteSingleDisjunctBackward(const llvm::Function &F,
                                     llvm::BasicBlock *checkBB,
                                     const llvm::Instruction &checkInst,
                                     const DomainT &dom,
                                     const typename DomainT::State &blockEntry,
                                     const typename DomainT::State &badAtCheck,
                                     const LookupPredFn &lookupPredEntry,
                                     unsigned maxDepth) {
  using State = typename DomainT::State;
  if (dom.isBottom(badAtCheck) || dom.isBottom(blockEntry))
    return true;

  BackwardTransfer<DomainT> bt(dom);
  const llvm::Instruction *firstNonPhi = &*checkBB->getFirstNonPHI();
  const Transition segTrans =
      Transition::makeEdge(0, checkBB, checkBB, 0, 1, firstNonPhi, &checkInst);
  State curAtEntry = bt.backwardPost(segTrans, blockEntry, badAtCheck);
  if (dom.isBottom(curAtEntry))
    return true;

  if (checkBB == &F.getEntryBlock() || maxDepth == 0)
    return false;

  struct WorkItem {
    llvm::BasicBlock *bb = nullptr;
    State postAtEntry;
    unsigned depth = 0;
    llvm::SmallVector<const llvm::BasicBlock *, 8> path;
  };

  std::deque<WorkItem> worklist;
  WorkItem root;
  root.bb = checkBB;
  root.postAtEntry = std::move(curAtEntry);
  root.depth = 0;
  root.path.push_back(checkBB);
  worklist.push_back(std::move(root));

  constexpr std::size_t kMaxWorkSteps = 64;
  std::size_t steps = 0;

  while (!worklist.empty()) {
    WorkItem item = std::move(worklist.front());
    worklist.pop_front();

    if (++steps > kMaxWorkSteps)
      return false;
    if (item.bb == &F.getEntryBlock() || item.depth >= maxDepth)
      return false;

    for (llvm::BasicBlock *pred : llvm::predecessors(item.bb)) {
      if (!pred)
        return false;
      std::optional<State> predEntryOpt = lookupPredEntry(pred);
      if (!predEntryOpt.has_value())
        return false; // Unmodeled predecessor: conservatively refuse to refute.
      if (dom.isBottom(*predEntryOpt))
        continue; // Dead predecessor path.

      // Avoid cycles unsoundly dropping loop iterations: if pred is already
      // on the current backward path, conservatively refuse to refute.
      if (std::find(item.path.begin(), item.path.end(), pred) !=
          item.path.end()) {
        return false;
      }

      const Transition edgeT = Transition::makeEdge(0, pred, item.bb, 0, 0);
      State backAtPredEntry =
          bt.backwardPost(edgeT, *predEntryOpt, item.postAtEntry);
      if (dom.isBottom(backAtPredEntry))
        continue; // Predecessor path refuted.

      if (pred == &F.getEntryBlock() || item.depth + 1 >= maxDepth)
        return false;

      WorkItem nextItem;
      nextItem.bb = pred;
      nextItem.postAtEntry = std::move(backAtPredEntry);
      nextItem.depth = item.depth + 1;
      nextItem.path = item.path;
      nextItem.path.push_back(pred);
      worklist.push_back(std::move(nextItem));
    }
  }
  return true;
}

template <typename DomainT> struct BackwardWarningRefuter {
  template <typename LookupPredFn>
  static bool tryRefute(const llvm::Function &F, llvm::BasicBlock *checkBB,
                        const llvm::Instruction &checkInst, PropertyKind kind,
                        const DomainT &dom,
                        const typename DomainT::State &blockEntry,
                        const typename DomainT::State &preCheckState,
                        const LookupPredFn &lookupPredEntry,
                        unsigned maxDepth) {
    if constexpr (IsBackwardRefinableBase<DomainT>::value) {
      auto disjuncts =
          buildViolatingPostStates(dom, preCheckState, checkInst, kind);
      if (!disjuncts.has_value())
        return false;
      for (const auto &bad : *disjuncts) {
        if (!tryRefuteSingleDisjunctBackward(F, checkBB, checkInst, dom,
                                             blockEntry, bad, lookupPredEntry,
                                             maxDepth)) {
          return false;
        }
      }
      return true;
    } else {
      (void)F;
      (void)checkBB;
      (void)checkInst;
      (void)kind;
      (void)dom;
      (void)blockEntry;
      (void)preCheckState;
      (void)lookupPredEntry;
      (void)maxDepth;
      return false;
    }
  }
};

template <typename D1, typename D2, typename Policy>
struct BackwardWarningRefuter<ReducedDomainProduct<Transition, D1, D2, Policy>> {
  using Dom = ReducedDomainProduct<Transition, D1, D2, Policy>;
  using State = typename Dom::State;

  template <typename LookupPredFn>
  static bool tryRefute(const llvm::Function &F, llvm::BasicBlock *checkBB,
                        const llvm::Instruction &checkInst, PropertyKind kind,
                        const Dom &dom, const State &blockEntry,
                        const State &preCheckState,
                        const LookupPredFn &lookupPredEntry,
                        unsigned maxDepth) {
    auto lookup1 = [&](const llvm::BasicBlock *b)
        -> std::optional<typename D1::State> {
      if (auto st = lookupPredEntry(b))
        return st->first;
      return std::nullopt;
    };
    if (BackwardWarningRefuter<D1>::tryRefute(
            F, checkBB, checkInst, kind, dom.firstDomain(), blockEntry.first,
            preCheckState.first, lookup1, maxDepth)) {
      return true;
    }
    auto lookup2 = [&](const llvm::BasicBlock *b)
        -> std::optional<typename D2::State> {
      if (auto st = lookupPredEntry(b))
        return st->second;
      return std::nullopt;
    };
    return BackwardWarningRefuter<D2>::tryRefute(
        F, checkBB, checkInst, kind, dom.secondDomain(), blockEntry.second,
        preCheckState.second, lookup2, maxDepth);
  }
};

template <> struct BackwardWarningRefuter<ReducedSplitWrappedKnownBitsDomain> {
  using State = ReducedSplitWrappedKnownBitsState;

  template <typename LookupPredFn>
  static bool tryRefute(const llvm::Function &F, llvm::BasicBlock *checkBB,
                        const llvm::Instruction &checkInst, PropertyKind kind,
                        const ReducedSplitWrappedKnownBitsDomain &dom,
                        const State &blockEntry, const State &preCheckState,
                        const LookupPredFn &lookupPredEntry,
                        unsigned maxDepth) {
    auto lookupSW = [&](const llvm::BasicBlock *b)
        -> std::optional<SplitWrappedIntervalState> {
      if (auto st = lookupPredEntry(b))
        return st->splitWrapped;
      return std::nullopt;
    };
    if (BackwardWarningRefuter<SplitWrappedIntervalDomain>::tryRefute(
            F, checkBB, checkInst, kind, dom.splitWrappedDomain(),
            blockEntry.splitWrapped, preCheckState.splitWrapped, lookupSW,
            maxDepth)) {
      return true;
    }
    auto lookupKB = [&](const llvm::BasicBlock *b)
        -> std::optional<KnownBitsState> {
      if (auto st = lookupPredEntry(b))
        return st->knownBits;
      return std::nullopt;
    };
    return BackwardWarningRefuter<KnownBitsDomain>::tryRefute(
        F, checkBB, checkInst, kind, dom.knownBitsDomain(),
        blockEntry.knownBits, preCheckState.knownBits, lookupKB, maxDepth);
  }
};

template <typename BaseDomT>
struct BackwardWarningRefuter<PartitioningDomain<Transition, BaseDomT>> {
  using Dom = PartitioningDomain<Transition, BaseDomT>;
  using BaseState = typename BaseDomT::State;
  using State = PartitioningState<BaseState>;

  template <typename LookupPredFn>
  static bool tryRefute(const llvm::Function &F, llvm::BasicBlock *checkBB,
                        const llvm::Instruction &checkInst, PropertyKind kind,
                        const Dom &dom, const State &blockEntry,
                        const State &preCheckState,
                        const LookupPredFn &lookupPredEntry,
                        unsigned maxDepth) {
    if (dom.isBottom(preCheckState) || dom.isBottom(blockEntry))
      return true;
    const BaseState collapsedEntry = dom.collapse(blockEntry);
    auto lookupCollapsed =
        [&](const llvm::BasicBlock *b) -> std::optional<BaseState> {
      if (auto st = lookupPredEntry(b))
        return dom.collapse(*st);
      return std::nullopt;
    };
    for (const auto &kv : preCheckState.partitions()) {
      if (dom.baseDomain().isBottom(kv.second))
        continue;
      BaseState partEntry = dom.baseDomain().bottom();
      for (const auto &ek : blockEntry.partitions()) {
        if (!dom.baseDomain().isBottom(ek.second) &&
            kv.first.isCompatibleWith(ek.first)) {
          partEntry = dom.baseDomain().join(partEntry, ek.second);
        }
      }
      if (dom.baseDomain().isBottom(partEntry))
        partEntry = collapsedEntry;
      if (!BackwardWarningRefuter<BaseDomT>::tryRefute(
              F, checkBB, checkInst, kind, dom.baseDomain(), partEntry,
              kv.second, lookupCollapsed, maxDepth)) {
        return false;
      }
    }
    return true;
  }
};

template <typename DomainT, typename LookupPredFn>
bool tryRefuteWarningBackward(const llvm::Function &F,
                              llvm::BasicBlock *checkBB,
                              const llvm::Instruction &checkInst,
                              PropertyKind kind, const DomainT &dom,
                              const typename DomainT::State &blockEntry,
                              const typename DomainT::State &preCheckState,
                              const LookupPredFn &lookupPredEntry,
                              unsigned maxDepth) {
  return BackwardWarningRefuter<DomainT>::tryRefute(
      F, checkBB, checkInst, kind, dom, blockEntry, preCheckState,
      lookupPredEntry, maxDepth);
}

//===----------------------------------------------------------------------===//
// Companion Domain Runner (LifetimeDomain & UninitializedDomain)
//===----------------------------------------------------------------------===//

template <typename CompanionDomT> struct CompanionAnalysis {
  using State = typename CompanionDomT::State;

  CompanionDomT domain;
  SifaStats stats;
  NeverFluid<State> fluid;
  MapBasedStorage<const llvm::BasicBlock *, State> storage;
  std::unique_ptr<IcfgInterpreter<State>> icfg;
  std::unique_ptr<DagInterpreter<Transition, State>> dagIpr;
  std::unique_ptr<FixpointLoopSummarizer<Transition, State>> loopSum;
  std::unique_ptr<WtoInterpreter<State>> wtoIpr;
  std::unique_ptr<InterpretCallSummarizer<State>> callSum;

  CompanionAnalysis(lotus::AliasAnalysisWrapper *aa,
                    const symabs_ai::HeapRegionOracle *oracle)
      : domain(nullptr, aa, oracle) {}

  State entryStateFor(const llvm::BasicBlock *bb) const {
    auto it = storage.getMap().find(bb);
    return (it != storage.getMap().end()) ? it->second : domain.bottom();
  }
};

template <typename CompanionDomT>
std::unique_ptr<CompanionAnalysis<CompanionDomT>> runCompanionDomainAnalysis(
    const llvm::Module &M, const std::vector<CallGraph::LOI> &lois,
    bool interprocedural, llvm::ArrayRef<const llvm::Function *> icfgEntries,
    const llvm::Function *singleEntryFn,
    const typename CompanionDomT::State &initialState, SifaEngineKind engine,
    const LoopFixpointOptions &loopOpts, const CallSummarizerOptions &callOpts,
    const symabs_ai::HeapRegionOracle *oracle) {
  using State = typename CompanionDomT::State;
  auto comp = std::make_unique<CompanionAnalysis<CompanionDomT>>(
      oracle ? oracle->getAliasAnalysis() : nullptr, oracle);

  if (!interprocedural) {
    if (!singleEntryFn)
      return comp;
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(lois.size());
    for (const auto &loi : lois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));
    NoOpEnterCallRegistrar<State> noop;
    if (engine == SifaEngineKind::Wto) {
      WtoInterpreter<State> wtoIpr(comp->stats, comp->domain, comp->fluid,
                                   loopOpts);
      std::unordered_set<const llvm::BasicBlock *> loiSet(loiBlocks.begin(),
                                                          loiBlocks.end());
      std::unordered_set<const llvm::Function *> emptyEnters;
      wtoIpr.interpretProcedure(*singleEntryFn, initialState, loiSet,
                                emptyEnters, comp->storage, noop, nullptr);
    } else {
      ProcedureResources res(comp->stats, *singleEntryFn, loiBlocks);
      DagInterpreter<Transition, State> ipr(comp->stats, comp->domain,
                                            comp->fluid);
      FixpointLoopSummarizer<Transition, State> loopSum(
          comp->stats, comp->domain, comp->fluid, ipr, nullptr, loopOpts);
      ipr.setLoopSummarizer(loopSum);
      ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                             initialState, comp->storage, noop);
    }
    comp->storage.addDefaultsAndGetMap(loiBlocks, comp->domain.bottom());
    return comp;
  }

  if (engine == SifaEngineKind::Wto) {
    WtoIcfgInterpreter<State> wtoIcfg(M, icfgEntries, lois, comp->stats,
                                      comp->domain, comp->fluid, initialState,
                                      oracle, loopOpts, callOpts);
    wtoIcfg.interpret(comp->storage);
    comp->wtoIpr = std::make_unique<WtoInterpreter<State>>(
        comp->stats, comp->domain, comp->fluid, loopOpts);
    WtoInterpreter<State> *wtoPtr = comp->wtoIpr.get();
    auto *csHolder = &comp->callSum;
    comp->callSum = std::make_unique<InterpretCallSummarizer<State>>(
        comp->stats, M, comp->domain,
        [wtoPtr, csHolder](const llvm::Function &callee,
                           const State &entryIn) -> State {
          return wtoPtr->interpretForReturn(callee, entryIn, csHolder->get());
        },
        callOpts);
  } else {
    comp->icfg = std::make_unique<IcfgInterpreter<State>>(
        M, icfgEntries, lois, comp->stats, comp->domain, comp->fluid,
        initialState, oracle);
    comp->icfg->setLoopFixpointOptions(loopOpts);
    comp->icfg->setCallSummarizerOptions(callOpts);
    comp->icfg->interpret(comp->storage);
    comp->dagIpr = std::make_unique<DagInterpreter<Transition, State>>(
        comp->stats, comp->domain, comp->fluid);
    comp->loopSum = std::make_unique<FixpointLoopSummarizer<Transition, State>>(
        comp->stats, comp->domain, comp->fluid, *comp->dagIpr, nullptr,
        loopOpts);
    comp->dagIpr->setLoopSummarizer(*comp->loopSum);
    comp->callSum = std::make_unique<InterpretCallSummarizer<State>>(
        comp->stats, M, comp->icfg->procedureResourceCache(), *comp->dagIpr,
        comp->domain, callOpts);
    comp->dagIpr->setCallSummarizer(comp->callSum.get());
  }
  return comp;
}

void seedNonZeroEntryGlobals(
    NonZeroState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(eg.key, eg.value.intVal.isZero()
                                                 ? NonZeroFact::Zero
                                                 : NonZeroFact::NonZero);
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.regionMemory().strongUpdate(eg.key, NonZeroFact::Zero);
      } else if (eg.value.kind ==
                 symabs_ai::ConstantScalarInit::Kind::Pointer) {
        st.regionMemory().strongUpdate(eg.key, NonZeroFact::NonZero);
      }
    }
  }
}

template <typename BaseDomainT> struct NativeCheckExtras {
  using ProductState = std::pair<typename BaseDomainT::State, NonZeroState>;
  const std::unordered_map<const llvm::BasicBlock *, ProductState>
      *allEntryStates = nullptr;
  const std::unordered_set<const llvm::BasicBlock *> *analyzedBlocks = nullptr;
  bool enableBackwardRefinement = false;
  unsigned backwardRefinementDepth = 4;
  const LifetimeDomain *lifetimeDomain = nullptr;
  const LifetimeState *lifetimeEntryState = nullptr;
  ICallSummarizer<LifetimeState> *lifetimeCallSum = nullptr;
  const UninitializedDomain *uninitDomain = nullptr;
  const UninitializedState *uninitEntryState = nullptr;
  ICallSummarizer<UninitializedState> *uninitCallSum = nullptr;
};

template <typename BaseDomainT>
void checkBlockNative(
    const llvm::Module &M, const llvm::Function &F, llvm::BasicBlock *bb,
    const BaseDomainT &baseDom, const NonZeroDomain &nzDom,
    const typename CombinedQuery<BaseDomainT>::ProductState &entryState,
    llvm::ArrayRef<PropertyKind> properties,
    ICallSummarizer<typename CombinedQuery<BaseDomainT>::ProductState> *callSum,
    bool interprocedural, PropertyCheckReport &report,
    bool blockMustReachable = false,
    const symabs_ai::HeapRegionOracle *oracle = nullptr,
    const symabs_ai::MemorySafetyState *memoryState = nullptr,
    const NativeCheckExtras<BaseDomainT> &extras = {}) {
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
  const bool wantUaf = wantsProp(properties, PropertyKind::UseAfterFree);
  const bool wantDoubleFree = wantsProp(properties, PropertyKind::DoubleFree);
  const bool wantUninit = wantsProp(properties, PropertyKind::UninitializedRead);
  const bool wantAlign = wantsProp(properties, PropertyKind::PointerAlignment);
  const bool wantPtrCompare = wantsProp(properties, PropertyKind::PointerCompare);
  const bool wantUnsignedOverflow =
      wantsProp(properties, PropertyKind::UnsignedIntOverflow);
  symabs_ai::MemorySafetyState currentMemory =
      memoryState ? *memoryState : symabs_ai::MemorySafetyState(false);
  const bool useLifetimeDomain =
      extras.lifetimeDomain != nullptr && extras.lifetimeEntryState != nullptr;
  LifetimeState curLifetime = useLifetimeDomain ? *extras.lifetimeEntryState
                                                : LifetimeState::top();
  const bool useUninitDomain =
      extras.uninitDomain != nullptr && extras.uninitEntryState != nullptr;
  UninitializedState curUninit = useUninitDomain ? *extras.uninitEntryState
                                                 : UninitializedState::top();

  auto lookupBaseEntry =
      [&](const llvm::BasicBlock *predBB) -> std::optional<BaseState> {
    if (!predBB || !extras.allEntryStates)
      return std::nullopt;
    auto it = extras.allEntryStates->find(predBB);
    if (it != extras.allEntryStates->end())
      return it->second.first;
    if (extras.analyzedBlocks && extras.analyzedBlocks->count(predBB) != 0)
      return baseDom.bottom();
    return std::nullopt;
  };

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
      if (wantUnsignedOverflow) {
        if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          const unsigned op = BO->getOpcode();
          if (op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
              op == llvm::Instruction::Mul)
            report.addFinding({PropertyKind::UnsignedIntOverflow,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               I.getOpcodeName()});
        }
      }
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
        const bool memorySite = llvm::isa<llvm::LoadInst>(&I) ||
                                llvm::isa<llvm::StoreInst>(&I) ||
                                llvm::isa<llvm::AtomicRMWInst>(&I) ||
                                llvm::isa<llvm::AtomicCmpXchgInst>(&I) ||
                                llvm::isa<llvm::AllocaInst>(&I) ||
                                llvm::isa<llvm::AnyMemIntrinsic>(&I);
        if (memorySite) {
          if (wantUaf)
            report.addFinding({PropertyKind::UseAfterFree,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "memory access"});
          if (wantUninit)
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

  if (compoundDomain.isBottom(entryState)) {
    emitRemainingUnreachable(bb->begin());
    return;
  }

  ProductState cur = entryState;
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
    const auto init = currentMemory.queryPointerInit(
        F, &I, ptr, bytes, ty, oracle, DL);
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
      if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(curPtr)) {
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
  auto nativeSameBacking = [&](const llvm::Value *a, const llvm::Value *b)
      -> std::optional<bool> {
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
      if (CombinedQuery<BaseDomainT>::queryZeroFact(cur, p) ==
              NonZeroFact::Zero ||
          CombinedQuery<BaseDomainT>::queryPointer(cur, p, oracle)
              .isDefinitelyNull()) {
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
    const PointerAbstractValue pv =
        CombinedQuery<BaseDomainT>::queryPointer(cur, ptr, oracle);
    if (hasGuaranteedNonNullBase(ptr) ||
        CombinedQuery<BaseDomainT>::queryZeroFact(cur, ptr) ==
            NonZeroFact::NonZero ||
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
                           &F, bb, &I, std::string(role) + " (oracle non-null)"});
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
    const PointerAbstractValue ptrPv =
        CombinedQuery<BaseDomainT>::queryPointer(cur, ptr, oracle);
    const Interval ptrRem =
        CombinedQuery<BaseDomainT>::queryPtrRemainingBytes(cur, ptr, oracle);
    const bool nonEmptyAccess = !accessBytes.lo || *accessBytes.lo > 0;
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
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, &F, bb, &I, role});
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
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, &F, bb, &I, role});
          return;
        }
      }
      report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                         &F, bb, &I,
                         std::string(role) + " (unknown object size)"});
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
      report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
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
            } else if (CombinedQuery<BaseDomainT>::isDefinitelyNonZeroInt(
                           cur, cond, cond->getType()->getIntegerBitWidth())) {
              v = PropertyVerdict::Safe;
            } else if (CombinedQuery<BaseDomainT>::isDefinitelyZeroInt(cur,
                                                                        cond)) {
              v = PropertyVerdict::Error;
            }
            if (v == PropertyVerdict::Warning &&
                extras.enableBackwardRefinement &&
                tryRefuteWarningBackward(F, bb, I, PropertyKind::Assertion,
                                         baseDom, entryState.first, cur.first,
                                         lookupBaseEntry,
                                         extras.backwardRefinementDepth)) {
              v = PropertyVerdict::Safe;
              detail += " (refuted by backward refinement)";
            }
            recordFinding(PropertyKind::Assertion, v, I, std::move(detail));
            if (v == PropertyVerdict::Error)
              forceRemainingUnreachable = true;
          }
          if (!forceRemainingUnreachable) {
            cur.first = assumeConditionIfSupported(baseDom, cur.first, cond,
                                                   true);
            cur.second = nzDom.assumeCondition(cur.second, cond, true);
            if (useLifetimeDomain)
              curLifetime =
                  extras.lifetimeDomain->assumeCondition(curLifetime, cond, true);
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
          cur.first =
              assumeConditionIfSupported(baseDom, cur.first, cond, true);
          cur.second = nzDom.assumeCondition(cur.second, cond, true);
          if (useLifetimeDomain)
            curLifetime =
                extras.lifetimeDomain->assumeCondition(curLifetime, cond, true);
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
        if (CombinedQuery<BaseDomainT>::isDefinitelyNonZeroInt(cur, divisor,
                                                              bw)) {
          v = PropertyVerdict::Safe;
        } else if (CombinedQuery<BaseDomainT>::isDefinitelyZeroInt(cur,
                                                                   divisor)) {
          v = PropertyVerdict::Error;
        }
      }
      if (v == PropertyVerdict::Warning && extras.enableBackwardRefinement &&
          tryRefuteWarningBackward(F, bb, I, PropertyKind::DivisionByZero,
                                   baseDom, entryState.first, cur.first,
                                   lookupBaseEntry,
                                   extras.backwardRefinementDepth)) {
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
      if (v == PropertyVerdict::Warning && extras.enableBackwardRefinement &&
          tryRefuteWarningBackward(F, bb, I, PropertyKind::ShiftOutOfBounds,
                                   baseDom, entryState.first, cur.first,
                                   lookupBaseEntry,
                                   extras.backwardRefinementDepth)) {
        v = PropertyVerdict::Safe;
        detail += " (refuted by backward refinement)";
      }
      recordFinding(PropertyKind::ShiftOutOfBounds, v, I, std::move(detail));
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
          recordFinding(PropertyKind::SignedIntOverflow, v, I,
                        I.getOpcodeName());
        }
      }
    }

    if (wantUnsignedOverflow) {
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        const unsigned op = BO->getOpcode();
        if (op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
            op == llvm::Instruction::Mul) {
          PropertyVerdict v = PropertyVerdict::Warning;
          if (BO->getType()->isIntegerTy() &&
              BO->getType()->getIntegerBitWidth() <= 64) {
            const unsigned bw = BO->getType()->getIntegerBitWidth();
            const __int128 maxU = (static_cast<__int128>(1) << bw) - 1;
            auto unsignedInterval = [&](const llvm::Value *val) {
              Interval iv = CombinedQuery<BaseDomainT>::queryInterval(cur, val);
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
        auto targetOpt = resolveStaticTargetInterval<BaseDomainT>(cur, ptr, DL);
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
            CombinedQuery<BaseDomainT>::queryZeroFact(cur, ptr) ==
                NonZeroFact::Zero) {
          report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Safe,
                             &F, bb, &I, "free (null)"});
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

    auto trackRead = [&](const llvm::Value *ptr, uint64_t bytes,
                         llvm::Type *ty, llvm::StringRef role) {
      if (!ptr)
        return;
      if (wantUaf)
        memoryRecord(PropertyKind::UseAfterFree,
                     memoryLifetimeVerdict(I, ptr), I, role);
      if (wantUninit)
        memoryRecord(PropertyKind::UninitializedRead,
                     memoryInitVerdict(I, ptr, bytes, ty), I, role);
    };
    auto trackWrite = [&](const llvm::Value *ptr, llvm::StringRef role) {
      if (wantUaf && ptr)
        memoryRecord(PropertyKind::UseAfterFree,
                     memoryLifetimeVerdict(I, ptr), I, role);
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
      const uint64_t req = requested ? requested->value()
                                    : DL.getABITypeAlign(ty).value();
      const llvm::Value *root = nativePointerRoot(ptr);
      bool known = false;
      bool aligned = false;
      if (const auto *AI = llvm::dyn_cast_or_null<llvm::AllocaInst>(root)) {
        const uint64_t base = AI->getAlign().value();
        aligned = base % std::max<uint64_t>(1, req) == 0;
        known = true;
      } else if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(root)) {
        const llvm::MaybeAlign ga = GV->getAlign();
        const uint64_t base = ga ? ga->value() : DL.getPreferredAlign(GV).value();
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
      const uint64_t bytes = LI->getType()->isSized()
                                 ? DL.getTypeStoreSize(LI->getType()).getFixedSize()
                                 : 0;
      trackRead(LI->getPointerOperand(), bytes, LI->getType(), "load");
      trackAlignment(LI->getPointerOperand(), "load");
    } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
      trackWrite(SI->getPointerOperand(), "store");
      trackAlignment(SI->getPointerOperand(), "store");
    } else if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      const uint64_t bytes = RMW->getValOperand()->getType()->isSized()
                                 ? DL.getTypeStoreSize(RMW->getValOperand()->getType()).getFixedSize()
                                 : 0;
      trackRead(RMW->getPointerOperand(), bytes,
                RMW->getValOperand()->getType(), "atomicrmw");
      trackAlignment(RMW->getPointerOperand(), "atomicrmw");
    } else if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      const uint64_t bytes = CX->getCompareOperand()->getType()->isSized()
                                 ? DL.getTypeStoreSize(CX->getCompareOperand()->getType()).getFixedSize()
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
              CombinedQuery<BaseDomainT>::queryZeroFact(cur, freePtr) ==
                  NonZeroFact::Zero) {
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
          const auto same = nativeSameBacking(IC->getOperand(0), IC->getOperand(1));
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
          const auto same = nativeSameBacking(P0->getPointerOperand(), P1->getPointerOperand());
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
      if (hasDefinedCallee && callSum) {
        const Transition callT = Transition::makeReturnSummary(
            0, bb, bb, 0, 1, callee, CB);
        const ProductState stateAfterCall =
            compoundDomain.postCall(callT, cur);
        const ProductState summary = callSum->summarizeCall(
            callT, callee->getName().str(), stateAfterCall);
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
      if (useLifetimeDomain) {
        if (hasDefinedCallee && extras.lifetimeCallSum) {
          const Transition callT = Transition::makeReturnSummary(
              0, bb, bb, 0, 1, callee, CB);
          const LifetimeState afterCall =
              extras.lifetimeDomain->postCall(callT, curLifetime);
          const LifetimeState summary = extras.lifetimeCallSum->summarizeCall(
              callT, callee->getName().str(), afterCall);
          curLifetime =
              extras.lifetimeDomain->postReturn(callT, curLifetime, summary);
        } else {
          const Transition stepT =
              Transition::makeEdge(0, bb, bb, 0, 1, &I, nextInst);
          curLifetime = extras.lifetimeDomain->post(stepT, curLifetime);
        }
      }
      if (useUninitDomain) {
        if (hasDefinedCallee && extras.uninitCallSum) {
          const Transition callT = Transition::makeReturnSummary(
              0, bb, bb, 0, 1, callee, CB);
          const UninitializedState afterCall =
              extras.uninitDomain->postCall(callT, curUninit);
          const UninitializedState summary =
              extras.uninitCallSum->summarizeCall(
                  callT, callee->getName().str(), afterCall);
          curUninit =
              extras.uninitDomain->postReturn(callT, curUninit, summary);
        } else {
          const Transition stepT =
              Transition::makeEdge(0, bb, bb, 0, 1, &I, nextInst);
          curUninit = extras.uninitDomain->post(stepT, curUninit);
        }
      }
    } else {
      const Transition stepT =
          Transition::makeEdge(0, bb, bb, 0, 1, &I, nextInst);
      cur = compoundDomain.post(stepT, cur);
      if (useLifetimeDomain)
        curLifetime = extras.lifetimeDomain->post(stepT, curLifetime);
      if (useUninitDomain)
        curUninit = extras.uninitDomain->post(stepT, curUninit);
    }
    if (oracle)
      currentMemory.applyInstruction(F, I, oracle, DL);
  }
}

std::vector<int64_t> trimThresholdsCentered(std::vector<int64_t> raw,
                                            std::size_t maxCount) {
  std::sort(raw.begin(), raw.end());
  raw.erase(std::unique(raw.begin(), raw.end()), raw.end());
  if (raw.size() <= maxCount || maxCount < 2)
    return raw;
  std::vector<int64_t> kept;
  kept.reserve(maxCount);
  const auto zeroIt = std::lower_bound(raw.begin(), raw.end(), int64_t{0});
  const std::size_t zeroPos = static_cast<std::size_t>(zeroIt - raw.begin());
  const std::size_t negBudget = std::min<std::size_t>(zeroPos, maxCount / 4);
  const std::size_t startIdx = zeroPos - negBudget;
  const std::size_t endIdx = std::min(raw.size(), startIdx + maxCount - 2);
  kept.push_back(raw.front());
  for (std::size_t i = startIdx; i < endIdx; ++i)
    kept.push_back(raw[i]);
  kept.push_back(raw.back());
  std::sort(kept.begin(), kept.end());
  kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
  return kept;
}

std::vector<int64_t> collectPropertyThresholds(const llvm::Function &F,
                                               std::size_t maxCount = 64) {
  std::vector<int64_t> raw = collectLoopThresholds(F, maxCount);
  auto pushWithNeighbors = [&](int64_t c) {
    raw.push_back(c);
    if (c > std::numeric_limits<int64_t>::min())
      raw.push_back(c - 1);
    if (c < std::numeric_limits<int64_t>::max())
      raw.push_back(c + 1);
  };
  auto pushConst = [&](const llvm::Value *v) {
    const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
    if (!CI || CI->getBitWidth() <= 1 || CI->getBitWidth() > 64)
      return;
    const int64_t s = CI->getSExtValue();
    pushWithNeighbors(s);
    if (CI->getBitWidth() < 64) {
      const int64_t u = static_cast<int64_t>(CI->getZExtValue());
      if (u != s)
        pushWithNeighbors(u);
    }
  };
  for (const llvm::BasicBlock &BB : F) {
    for (const llvm::Instruction &I : BB) {
      if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        pushConst(Cmp->getOperand(0));
        pushConst(Cmp->getOperand(1));
      } else if (const auto *SW = llvm::dyn_cast<llvm::SwitchInst>(&I)) {
        unsigned added = 0;
        for (const auto &c : SW->cases()) {
          pushConst(c.getCaseValue());
          if (++added >= 16)
            break;
        }
      }
      if (raw.size() >= maxCount * 4)
        break;
    }
    if (raw.size() >= maxCount * 4)
      break;
  }
  return trimThresholdsCentered(std::move(raw), maxCount);
}

template <typename BaseDomainT>
PropertyCheckReport runNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction, const BaseDomainT &baseDom,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    const symabs_ai::HeapRegionOracle *oracle = nullptr,
    const SifaPropertyOptions *propOpts = nullptr) {
  using BaseState = typename BaseDomainT::State;
  using ProductState = std::pair<BaseState, NonZeroState>;

  PropertyCheckReport report;
  report.properties.assign(properties.begin(), properties.end());
  if (properties.empty() || entryFunctions.empty())
    return report;

  ReachableFunctions reachableFns;
  std::vector<const llvm::Function *> targetFuncs;
  if (filterFunction) {
    targetFuncs.push_back(filterFunction);
  } else if (interprocedural) {
    reachableFns = gatherReachableDefinedFunctions(M, entryFunctions, oracle);
    targetFuncs = reachableFns.all;
  } else {
    targetFuncs.assign(entryFunctions.begin(), entryFunctions.end());
  }

  std::vector<CallGraph::LOI> lois =
      gatherCheckLoisForFunctions(targetFuncs, properties);
  if (lois.empty())
    return report;

  const bool enableBackwardRefinement =
      propOpts && propOpts->enableBackwardRefinement;
  const unsigned backwardRefinementDepth =
      propOpts ? propOpts->backwardRefinementDepth : 4;

  // When backward warning refinement is enabled, also collect forward entry
  // states for CFG predecessor blocks up to `backwardRefinementDepth` hops
  // from check sites so backward CFG traversal has sound predecessor invariants.
  std::vector<CallGraph::LOI> interpretLois = lois;
  std::unordered_set<const llvm::BasicBlock *> analyzedBlockSet;
  for (const auto &loi : lois)
    analyzedBlockSet.insert(loi.second);
  if (enableBackwardRefinement && backwardRefinementDepth > 0) {
    struct PredQueueItem {
      const llvm::Function *fn;
      const llvm::BasicBlock *bb;
      unsigned depth;
    };
    std::deque<PredQueueItem> q;
    for (const auto &loi : lois)
      q.push_back({loi.first, loi.second, 0});
    while (!q.empty()) {
      PredQueueItem curItem = q.front();
      q.pop_front();
      if (curItem.depth >= backwardRefinementDepth || !curItem.bb)
        continue;
      for (const llvm::BasicBlock *pred : llvm::predecessors(curItem.bb)) {
        if (!pred)
          continue;
        if (analyzedBlockSet.insert(pred).second) {
          interpretLois.emplace_back(curItem.fn,
                                     const_cast<llvm::BasicBlock *>(pred));
          q.push_back({curItem.fn, pred, curItem.depth + 1});
        }
      }
    }
  }

  std::unordered_map<
      const llvm::Function *,
      std::map<const llvm::BasicBlock *, symabs_ai::MemorySafetyState>>
      memoryStatesByFunction;
  const bool wantLifetimeCompanion =
      wantsProp(properties, PropertyKind::UseAfterFree) ||
      wantsProp(properties, PropertyKind::DoubleFree);
  const bool wantUninitCompanion =
      wantsProp(properties, PropertyKind::UninitializedRead);
  const bool needsMemoryTracker =
      wantLifetimeCompanion || wantUninitCompanion ||
      wantsProp(properties, PropertyKind::PointerAlignment) ||
      wantsProp(properties, PropertyKind::PointerCompare);
  if (oracle && needsMemoryTracker) {
    for (const llvm::Function *tf : targetFuncs) {
      if (tf && !tf->isDeclaration() && !tf->empty())
        memoryStatesByFunction.emplace(
            tf, symabs_ai::computeFunctionMemorySafetyStates(
                    *tf, oracle, M.getDataLayout()));
    }
  }

  const std::unordered_set<const llvm::BasicBlock *> mustBlocks =
      interprocedural
          ? symabs_ai::computeMustReachableBlocks(entryFunctions)
          : symabs_ai::computeMustReachableBlocks(
                llvm::ArrayRef<const llvm::Function *>{entryFunctions.front()});

  NonZeroDomain nzDom(nullptr, oracle ? oracle->getAliasAnalysis() : nullptr,
                      oracle);
  CompoundDomain<Transition, BaseState, NonZeroState> compoundDomain(baseDom,
                                                                      nzDom);
  NeverFluid<ProductState> fluid;
  SifaStats stats;

  ProductState entryInit = compoundDomain.top();
  if constexpr (std::is_same_v<BaseDomainT, UninitializedDomain>) {
    UninitializedDomain::seedGlobalInitializers(entryInit.first, M, oracle);
  } else if constexpr (std::is_same_v<BaseDomainT, LifetimeDomain>) {
    LifetimeDomain::seedGlobals(entryInit.first, M, oracle);
  }
  if (oracle && entryFunctions.size() == 1 && entryFunctions.front() != nullptr) {
    auto inits =
        oracle->collectEntryGlobalInitializers(*entryFunctions.front());
    if (!inits.empty()) {
      seedBaseEntryGlobals(entryInit.first, inits, oracle);
      seedNonZeroEntryGlobals(entryInit.second, inits);
    }
  }

  const SifaEngineKind engine =
      propOpts ? propOpts->engine : SifaEngineKind::Regex;
  LoopFixpointOptions loopOpts;
  CallSummarizerOptions callOpts;
  if (propOpts) {
    loopOpts.widenDelay = propOpts->loopWidenDelay;
    loopOpts.enableNarrowing = propOpts->enableNarrowing;
    loopOpts.narrowingIterations = propOpts->narrowingIterations;
    callOpts.callStringDepth = propOpts->callStringDepth;
    callOpts.maxCacheEntriesPerCallee = propOpts->maxCallCacheEntries;
    callOpts.widenDelay = propOpts->loopWidenDelay;
    callOpts.analyzeRecursiveFunctions = propOpts->analyzeRecursiveFunctions;
  }

  if (!interprocedural) {
    const llvm::Function &F = *entryFunctions.front();
    if (!propOpts || propOpts->useLoopThresholds)
      loopOpts.thresholds = collectPropertyThresholds(F);
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(interpretLois.size());
    for (const auto &loi : interpretLois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));

    MapBasedStorage<const llvm::BasicBlock *, ProductState> storage;
    NoOpEnterCallRegistrar<ProductState> noop;
    if (engine == SifaEngineKind::Wto) {
      WtoInterpreter<ProductState> wtoIpr(stats, compoundDomain, fluid,
                                          loopOpts);
      std::unordered_set<const llvm::BasicBlock *> loiSet(loiBlocks.begin(),
                                                          loiBlocks.end());
      std::unordered_set<const llvm::Function *> emptyEnters;
      wtoIpr.interpretProcedure(F, entryInit, loiSet, emptyEnters, storage,
                                noop, nullptr);
    } else {
      ProcedureResources res(stats, F, loiBlocks);
      DagInterpreter<Transition, ProductState> ipr(stats, compoundDomain,
                                                   fluid);
      FixpointLoopSummarizer<Transition, ProductState> loopSum(
          stats, compoundDomain, fluid, ipr, nullptr, loopOpts);
      ipr.setLoopSummarizer(loopSum);

      ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                             entryInit, storage, noop);
    }
    storage.addDefaultsAndGetMap(loiBlocks, compoundDomain.bottom());

    std::unique_ptr<CompanionAnalysis<LifetimeDomain>> lifeComp;
    if (wantLifetimeCompanion) {
      LifetimeState lifeInit = LifetimeState::top();
      LifetimeDomain::seedGlobals(lifeInit, M, oracle);
      lifeComp = runCompanionDomainAnalysis<LifetimeDomain>(
          M, lois, /*interprocedural=*/false, {}, &F, lifeInit, engine,
          loopOpts, callOpts, oracle);
    }
    std::unique_ptr<CompanionAnalysis<UninitializedDomain>> uninitComp;
    if (wantUninitCompanion) {
      UninitializedState uninitInit = UninitializedState::top();
      UninitializedDomain::seedGlobalInitializers(uninitInit, M, oracle);
      uninitComp = runCompanionDomainAnalysis<UninitializedDomain>(
          M, lois, /*interprocedural=*/false, {}, &F, uninitInit, engine,
          loopOpts, callOpts, oracle);
    }

    for (const auto &loi : lois) {
      auto it = storage.getMap().find(loi.second);
      const ProductState st = (it != storage.getMap().end())
                                  ? it->second
                                  : compoundDomain.bottom();
      const symabs_ai::MemorySafetyState *memoryState = nullptr;
      auto msIt = memoryStatesByFunction.find(loi.first);
      if (msIt != memoryStatesByFunction.end()) {
        auto blockIt = msIt->second.find(loi.second);
        if (blockIt != msIt->second.end())
          memoryState = &blockIt->second;
      }
      NativeCheckExtras<BaseDomainT> extras;
      extras.allEntryStates = &storage.getMap();
      extras.analyzedBlocks = &analyzedBlockSet;
      extras.enableBackwardRefinement = enableBackwardRefinement;
      extras.backwardRefinementDepth = backwardRefinementDepth;
      LifetimeState lifeEntry;
      if (lifeComp) {
        lifeEntry = lifeComp->entryStateFor(loi.second);
        extras.lifetimeDomain = &lifeComp->domain;
        extras.lifetimeEntryState = &lifeEntry;
      }
      UninitializedState uninitEntry;
      if (uninitComp) {
        uninitEntry = uninitComp->entryStateFor(loi.second);
        extras.uninitDomain = &uninitComp->domain;
        extras.uninitEntryState = &uninitEntry;
      }
      checkBlockNative(M, *loi.first, const_cast<llvm::BasicBlock *>(loi.second),
                       baseDom, nzDom, st, properties, /*callSum=*/nullptr,
                       false, report, mustBlocks.count(loi.second) > 0, oracle,
                       memoryState, extras);
    }
    return report;
  }

  std::vector<const llvm::Function *> icfgEntries(entryFunctions.begin(),
                                                  entryFunctions.end());
  for (const llvm::Function *indFn : reachableFns.indirectEntries)
    icfgEntries.push_back(indFn);
  if (!propOpts || propOpts->useLoopThresholds) {
    std::vector<int64_t> modThresholds;
    for (const llvm::Function *tf : targetFuncs) {
      if (!tf || tf->isDeclaration() || tf->empty())
        continue;
      auto ft = collectPropertyThresholds(*tf, 32);
      modThresholds.insert(modThresholds.end(), ft.begin(), ft.end());
      if (modThresholds.size() > 256)
        break;
    }
    loopOpts.thresholds = trimThresholdsCentered(std::move(modThresholds), 64);
  }

  std::unique_ptr<CompanionAnalysis<LifetimeDomain>> lifeComp;
  if (wantLifetimeCompanion) {
    LifetimeState lifeInit = LifetimeState::top();
    LifetimeDomain::seedGlobals(lifeInit, M, oracle);
    lifeComp = runCompanionDomainAnalysis<LifetimeDomain>(
        M, lois, /*interprocedural=*/true, icfgEntries, nullptr, lifeInit,
        engine, loopOpts, callOpts, oracle);
  }
  std::unique_ptr<CompanionAnalysis<UninitializedDomain>> uninitComp;
  if (wantUninitCompanion) {
    UninitializedState uninitInit = UninitializedState::top();
    UninitializedDomain::seedGlobalInitializers(uninitInit, M, oracle);
    uninitComp = runCompanionDomainAnalysis<UninitializedDomain>(
        M, lois, /*interprocedural=*/true, icfgEntries, nullptr, uninitInit,
        engine, loopOpts, callOpts, oracle);
  }

  MapBasedStorage<const llvm::BasicBlock *, ProductState> storage;
  auto emitChecked =
      [&](ICallSummarizer<ProductState> *callSum,
          const MapBasedStorage<const llvm::BasicBlock *, ProductState> &stMap) {
        for (const auto &loi : lois) {
          auto it = stMap.getMap().find(loi.second);
          const ProductState st = (it != stMap.getMap().end())
                                      ? it->second
                                      : compoundDomain.bottom();
          const symabs_ai::MemorySafetyState *memoryState = nullptr;
          auto msIt = memoryStatesByFunction.find(loi.first);
          if (msIt != memoryStatesByFunction.end()) {
            auto blockIt = msIt->second.find(loi.second);
            if (blockIt != msIt->second.end())
              memoryState = &blockIt->second;
          }
          NativeCheckExtras<BaseDomainT> extras;
          extras.allEntryStates = &stMap.getMap();
          extras.analyzedBlocks = &analyzedBlockSet;
          extras.enableBackwardRefinement = enableBackwardRefinement;
          extras.backwardRefinementDepth = backwardRefinementDepth;
          LifetimeState lifeEntry;
          if (lifeComp) {
            lifeEntry = lifeComp->entryStateFor(loi.second);
            extras.lifetimeDomain = &lifeComp->domain;
            extras.lifetimeEntryState = &lifeEntry;
            extras.lifetimeCallSum = lifeComp->callSum.get();
          }
          UninitializedState uninitEntry;
          if (uninitComp) {
            uninitEntry = uninitComp->entryStateFor(loi.second);
            extras.uninitDomain = &uninitComp->domain;
            extras.uninitEntryState = &uninitEntry;
            extras.uninitCallSum = uninitComp->callSum.get();
          }
          checkBlockNative(M, *loi.first,
                           const_cast<llvm::BasicBlock *>(loi.second), baseDom,
                           nzDom, st, properties, callSum, true, report,
                           mustBlocks.count(loi.second) > 0, oracle,
                           memoryState, extras);
        }
      };

  if (engine == SifaEngineKind::Wto) {
    WtoIcfgInterpreter<ProductState> icfg(
        M, icfgEntries, interpretLois, stats, compoundDomain, fluid, entryInit,
        oracle, std::move(loopOpts), callOpts);
    icfg.interpret(
        storage,
        [&](WtoInterpreter<ProductState> &,
            ICallSummarizer<ProductState> *callSum,
            const MapBasedStorage<const llvm::BasicBlock *, ProductState> &stMap) {
          emitChecked(callSum, stMap);
        });
  } else {
    IcfgInterpreter<ProductState> icfg(M, icfgEntries, interpretLois, stats,
                                       compoundDomain, fluid, entryInit, oracle);
    icfg.setLoopFixpointOptions(std::move(loopOpts));
    icfg.setCallSummarizerOptions(callOpts);
    icfg.interpret(
        storage,
        [&](const ProcedureResourceCache &,
            DagInterpreter<Transition, ProductState> &,
            ICallSummarizer<ProductState> *callSum,
            const MapBasedStorage<const llvm::BasicBlock *, ProductState> &stMap) {
          emitChecked(callSum, stMap);
        });
  }
  return report;
}

bool isSafeCallToStep(const llvm::CallBase &CB) {
  if (CB.isTerminator())
    return false;
  auto isIntOrPtr = [](llvm::Type *ty) -> bool {
    return ty && (ty->isPointerTy() ||
                  (ty->isIntegerTy() && ty->getIntegerBitWidth() >= 1 &&
                   ty->getIntegerBitWidth() <= 64));
  };
  auto typeOk = [&](llvm::Type *ty) -> bool {
    if (!ty || ty->isVoidTy())
      return true;
    if (ty->isLabelTy() || ty->isMetadataTy() || ty->isTokenTy())
      return true;
    return isIntOrPtr(ty);
  };
  if (!typeOk(CB.getType()))
    return false;
  for (const auto &op : CB.operands()) {
    llvm::Value *v = op.get();
    if (!v || !typeOk(v->getType()))
      return false;
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
      if (CI->getBitWidth() > 64)
        return false;
    }
  }
  return true;
}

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

bool domainNeedsRegionModel(llvm::StringRef spec) {
  llvm::SmallVector<llvm::StringRef, 8> parts;
  spec.split(parts, ',');
  for (llvm::StringRef part : parts) {
    if (part.trim() == "RegionValues") {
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

  std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
  std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
  if (isAliasAnalysisEnabled(options.aliasAnalysis)) {
    aa = symabs_ai::createVerificationAliasAnalysis(
        const_cast<llvm::Module &>(M), options.aliasAnalysis);
    oracle = std::make_unique<symabs_ai::HeapRegionOracle>(M, aa.get());
  }

  ReachableFunctions reachableFns;
  std::vector<const llvm::Function *> targetFuncs;
  if (filterFunction) {
    targetFuncs.push_back(filterFunction);
  } else if (options.interprocedural) {
    reachableFns =
        gatherReachableDefinedFunctions(M, entryFunctions, oracle.get());
    targetFuncs = reachableFns.all;
  } else {
    targetFuncs.assign(entryFunctions.begin(), entryFunctions.end());
  }

  std::vector<CallGraph::LOI> lois =
      gatherCheckLoisForFunctions(targetFuncs, properties);
  if (lois.empty())
    return report;

  // Hybrid fast pre-filter: run Native Octagon first so sites already proven
  // Safe / Error / Unreachable avoid redundant Z3 calls while preserving exact
  // SymAbs precision/recall on all remaining Warning blocks.
  OctagonDomain octDom(nullptr, aa.get(), oracle.get());
  PropertyCheckReport nativeReport = runNativePropertyChecks(
      M, entryFunctions, filterFunction, octDom, properties,
      options.interprocedural, oracle.get(), &options);
  std::unordered_set<const llvm::BasicBlock *> seenNativeBlocks;
  std::unordered_set<const llvm::BasicBlock *> unresolvedBlocks;
  for (const auto &f : nativeReport.findings) {
    seenNativeBlocks.insert(f.block);
    if (f.verdict == PropertyVerdict::Warning)
      unresolvedBlocks.insert(f.block);
  }
  std::vector<CallGraph::LOI> unresolvedLois;
  for (const auto &loi : lois) {
    if (!seenNativeBlocks.count(loi.second) ||
        unresolvedBlocks.count(loi.second)) {
      unresolvedLois.push_back(loi);
    }
  }
  if (unresolvedLois.empty())
    return nativeReport;

  for (const auto &f : nativeReport.findings) {
    if (!unresolvedBlocks.count(f.block) && seenNativeBlocks.count(f.block))
      report.addFinding(f);
  }

  const std::unordered_set<const llvm::BasicBlock *> mustBlocks =
      options.interprocedural
          ? symabs_ai::computeMustReachableBlocks(entryFunctions)
          : symabs_ai::computeMustReachableBlocks(
                llvm::ArrayRef<const llvm::Function *>{entryFunctions.front()});

  bool hasModuleInvoke = false;
  if (options.interprocedural) {
    for (const llvm::Function *fn : targetFuncs) {
      if (!fn || fn->isDeclaration() || fn->empty())
        continue;
      for (const llvm::BasicBlock &BB : *fn) {
        if (llvm::isa<llvm::InvokeInst>(BB.getTerminator())) {
          hasModuleInvoke = true;
          break;
        }
      }
      if (hasModuleInvoke)
        break;
    }
  }

  const SifaSymAbsOptions &symOpt = options.symAbsOptions;
  std::string effectiveDomain = symOpt.abstractDomain;
  const bool useRegionModel =
      (oracle != nullptr) &&
      (symOpt.useRegionModel || domainNeedsRegionModel(effectiveDomain));
  if (useRegionModel && !domainNeedsRegionModel(effectiveDomain)) {
    if (llvm::StringRef(effectiveDomain).trim().empty())
      effectiveDomain = "Interval, RegionValues";
    else
      effectiveDomain += ", RegionValues";
  }

  symabs_ai::configparser::Config cfg;
  const bool enableModuleRecursive =
      options.interprocedural ? hasModuleInvoke : symOpt.recursive;
  cfg.set("ModuleContext", "Recursive", enableModuleRecursive);
  if (enableModuleRecursive) {
    cfg.set("ModuleContext", "MaxRecursionDepth", -1);
    cfg.set("ModuleContext", "MaxSummaryBlocks", 0);
  }
  cfg.set("Analyzer", "Variant", symOpt.analyzerVariant);
  cfg.set("AbstractDomain", "Variant", effectiveDomain);
  // SMT block checking correlates instructions by SSA Value*, so enable
  // full SSA value representation consistently across FunctionContext & ValueMapping.
  cfg.set("FunctionContext", "RepresentAllInstructions",
          symOpt.representAllInstructions);
  if (useRegionModel) {
    cfg.set("MemoryModel", "Variant", llvm::StringRef("RegionModel"));
    cfg.set("AliasAnalysis", "Variant", options.aliasAnalysis);
    if (entryFunctions.size() == 1 && entryFunctions.front() &&
        entryFunctions.front()->getName() == "main") {
      cfg.set("RegionModel", "SeedEntryGlobals", true);
    }
  } else if (domainNeedsBlockModel(effectiveDomain)) {
    cfg.set("MemoryModel", "Variant", llvm::StringRef("BlockModel"));
  }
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
  if (oracle)
    mctx.setHeapRegionOracle(oracle.get());
  auto rootFctx = mctx.createFunctionContext(rootFn);
  auto fragDecomp = symabs_ai::FragmentDecomposition::For(*rootFctx);
  symabs_ai::DomainConstructor domCtor(rootFctx->getConfig());
  auto analyzer = symabs_ai::Analyzer::New(*rootFctx, fragDecomp, domCtor);

  SifaSymAbsDomain symDom(*rootFctx, domCtor, *analyzer);
  NeverFluid<SymAbsState> fluid;
  SifaStats stats;
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;
  CallSummarizerOptions callOpts;
  callOpts.callStringDepth = options.callStringDepth;
  callOpts.maxCacheEntriesPerCallee = options.maxCallCacheEntries;
  callOpts.widenDelay = options.loopWidenDelay;
  callOpts.analyzeRecursiveFunctions = options.analyzeRecursiveFunctions;

  if (!options.interprocedural) {
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(unresolvedLois.size());
    for (const auto &loi : unresolvedLois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));

    MapBasedStorage<const llvm::BasicBlock *, SymAbsState> storage;
    NoOpEnterCallRegistrar<SymAbsState> noop;
    SymAbsState initial =
        symDom.makeTopAt(&rootFn->getEntryBlock(), /*after=*/false);
    symabs_ai::domains::seedEntryGlobalsInAbstractState(initial.get(),
                                                        *rootFctx);
    if (options.engine == SifaEngineKind::Wto) {
      WtoInterpreter<SymAbsState> wtoIpr(stats, symDom, fluid, loopOpts);
      std::unordered_set<const llvm::BasicBlock *> loiSet(loiBlocks.begin(),
                                                          loiBlocks.end());
      std::unordered_set<const llvm::Function *> emptyEnters;
      wtoIpr.interpretProcedure(*rootFn, initial, loiSet, emptyEnters, storage,
                                noop, nullptr);
    } else {
      ProcedureResources res(stats, *rootFn, loiBlocks);
      DagInterpreter<Transition, SymAbsState> ipr(stats, symDom, fluid);
      FixpointLoopSummarizer<Transition, SymAbsState> loopSum(
          stats, symDom, fluid, ipr, nullptr, loopOpts);
      ipr.setLoopSummarizer(loopSum);

      ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                             initial, storage, noop);
    }
    storage.addDefaultsAndGetMap(loiBlocks, symDom.bottom());

    for (const auto &loi : unresolvedLois) {
      auto it = storage.getMap().find(loi.second);
      SymAbsState st =
          (it != storage.getMap().end()) ? it->second : symDom.bottom();
      symabs_ai::checkBlockWithSymAbsState(
          symDom.functionContextFor(loi.first),
          const_cast<llvm::BasicBlock *>(loi.second), st.get(), properties,
          report, {}, mustBlocks.count(loi.second) > 0, oracle.get());
    }
    return report;
  }

  auto sharedSummarizer = std::make_unique<SymAbsContextCallSummarizer>(
      M, symDom, fluid, callOpts, loopOpts, options.engine);
  symDom.setContextSensitiveCallSummaries(true);
  symDom.setReturnSummaryResolver(
      [&](const llvm::CallBase &call, const symabs_ai::FunctionContext &callerFctx,
          const symabs_ai::ValueMapping &vmOut, const llvm::Function *callee,
          const symabs_ai::AbstractValue *summaryToken) {
        return sharedSummarizer->resolveReturnConstraint(
            call, callerFctx, vmOut, callee, summaryToken);
      });

  SymAbsState icfgInitial = symDom.top();
  if (entryFunctions.size() == 1) {
    symabs_ai::domains::seedEntryGlobalsInAbstractState(icfgInitial.get(),
                                                        *rootFctx);
  }
  MapBasedStorage<const llvm::BasicBlock *, SymAbsState> storage;
  if (options.engine == SifaEngineKind::Wto) {
    WtoIcfgInterpreter<SymAbsState> icfg(
        M, entryFunctions, unresolvedLois, stats, symDom, fluid, icfgInitial,
        oracle.get(), loopOpts, callOpts);
    icfg.setCallSummarizerFactory([&](WtoInterpreter<SymAbsState> &) {
      return std::unique_ptr<ICallSummarizer<SymAbsState>>(
          new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
    });
    icfg.interpret(storage);
  } else {
    IcfgInterpreter<SymAbsState> icfg(M, entryFunctions, unresolvedLois, stats,
                                      symDom, fluid, icfgInitial, oracle.get());
    icfg.setLoopFixpointOptions(loopOpts);
    icfg.setCallSummarizerOptions(callOpts);
    icfg.setCallSummarizerFactory([&](DagInterpreter<Transition, SymAbsState> &) {
      return std::unique_ptr<ICallSummarizer<SymAbsState>>(
          new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
    });
    icfg.interpret(storage);
  }

  std::unordered_map<const llvm::BasicBlock *, SymAbsState> mergedStates;
  for (const auto &kv : storage.getMap()) {
    mergedStates.emplace(kv.first, kv.second);
  }
  for (const llvm::Function *indFn : reachableFns.indirectEntries) {
    const std::vector<const llvm::Function *> indReach =
        gatherReachableDefinedFunctions(M, {indFn}, oracle.get()).all;
    std::unordered_set<const llvm::Function *> indReachSet(indReach.begin(),
                                                           indReach.end());
    std::vector<CallGraph::LOI> indLois;
    for (const auto &loi : unresolvedLois) {
      if (indReachSet.count(loi.first))
        indLois.push_back(loi);
    }
    if (indLois.empty())
      continue;
    auto *mutIndFn = const_cast<llvm::Function *>(indFn);
    SymAbsState indInit =
        symDom.makeTopAt(&mutIndFn->getEntryBlock(), /*after=*/false);
    MapBasedStorage<const llvm::BasicBlock *, SymAbsState> indStorage;
    if (options.engine == SifaEngineKind::Wto) {
      WtoIcfgInterpreter<SymAbsState> indIcfg(
          M, indFn, indLois, stats, symDom, fluid, indInit, oracle.get(),
          loopOpts, callOpts);
      indIcfg.setCallSummarizerFactory([&](WtoInterpreter<SymAbsState> &) {
        return std::unique_ptr<ICallSummarizer<SymAbsState>>(
            new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
      });
      indIcfg.interpret(indStorage);
    } else {
      IcfgInterpreter<SymAbsState> indIcfg(
          M, indFn, indLois, stats, symDom, fluid, indInit, oracle.get());
      indIcfg.setLoopFixpointOptions(loopOpts);
      indIcfg.setCallSummarizerOptions(callOpts);
      indIcfg.setCallSummarizerFactory(
          [&](DagInterpreter<Transition, SymAbsState> &) {
            return std::unique_ptr<ICallSummarizer<SymAbsState>>(
                new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
          });
      indIcfg.interpret(indStorage);
    }
    for (const auto &loi : indLois) {
      auto it = indStorage.getMap().find(loi.second);
      if (it == indStorage.getMap().end() || symDom.isBottom(it->second))
        continue;
      auto mIt = mergedStates.find(loi.second);
      if (mIt == mergedStates.end() || symDom.isBottom(mIt->second)) {
        mergedStates[loi.second] = it->second;
      } else {
        mIt->second = symDom.join(mIt->second, it->second);
      }
    }
  }

  symabs_ai::SymAbsCallAssumptionHook callHook =
      [&](const llvm::CallBase &CB, z3::solver &solver,
          symabs_ai::InstructionSemantics &instSem,
          const symabs_ai::Fragment &frag,
          const symabs_ai::ValueMapping &vmBefore) {
        const llvm::Function *callee = getDirectCalledFunction(CB);
        if (!callee || callee->isDeclaration() || callee->empty() ||
            llvm::isa<llvm::InvokeInst>(&CB)) {
          if (isSafeCallToStep(CB))
            solver.add(instSem.visit(const_cast<llvm::CallBase &>(CB)));
          return;
        }
        llvm::BasicBlock *cbBlock =
            const_cast<llvm::BasicBlock *>(CB.getParent());
        const llvm::Function *callerFn = cbBlock ? cbBlock->getParent() : nullptr;
        if (!callerFn)
          return;
        const symabs_ai::FunctionContext &callerFctx =
            symDom.functionContextFor(callerFn);
        z3::context &z3 = callerFctx.getZ3();
        const z3::expr_vector assertions = solver.assertions();
        z3::expr conj = z3.bool_val(true);
        for (unsigned ai = 0; ai < assertions.size(); ++ai)
          conj = conj && assertions[ai];

        SymAbsState beforeState = symDom.makeBottomAt(cbBlock, /*after=*/true);
        symDom.analyzerFor(callerFn).strongestConsequence(
            beforeState.get(), conj, vmBefore);
        if (symDom.isBottom(beforeState)) {
          solver.add(z3.bool_val(false));
          return;
        }
        const Transition callT = Transition::makeReturnSummary(
            0, cbBlock, cbBlock, 0, 1, callee, &CB);
        const SymAbsState calleeIn = symDom.postCall(callT, beforeState);
        const SymAbsState summary = sharedSummarizer->summarizeCall(
            callT, callee->getName().str(), calleeIn);
        if (symDom.isBottom(summary)) {
          solver.add(z3.bool_val(false));
          return;
        }
        auto vmAfter = symabs_ai::ValueMapping::after(
            callerFctx, frag, const_cast<llvm::CallBase *>(&CB));
        if (auto retC = sharedSummarizer->resolveReturnConstraint(
                CB, callerFctx, vmAfter, callee, summary.get())) {
          solver.add(*retC);
        }
        if (callee->onlyReadsMemory() || callee->doesNotAccessMemory())
          solver.add(vmBefore.memory() == vmAfter.memory());
        else
          solver.add(callerFctx.getMemoryModel().callInst(
              vmBefore.memory(), vmAfter.memory(), CB));
      };

  for (const auto &loi : unresolvedLois) {
    auto it = mergedStates.find(loi.second);
    SymAbsState st =
        (it != mergedStates.end()) ? it->second : symDom.bottom();
    symabs_ai::checkBlockWithSymAbsState(
        symDom.functionContextFor(loi.first),
        const_cast<llvm::BasicBlock *>(loi.second), st.get(), properties,
        report, callHook, mustBlocks.count(loi.second) > 0, oracle.get());
  }
  symDom.setReturnSummaryResolver({});
  return report;
}

PropertyCheckReport dispatchNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const SifaPropertyOptions &options) {
  llvm::StringRef domSpec = llvm::StringRef(options.abstractDomain).trim();
  if (domSpec.empty() || domSpec.equals_insensitive("Interval")) {
    IntervalDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Octagon")) {
    OctagonDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedOctagon")) {
    PackedOctagonDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Wrapped") ||
      domSpec.equals_insensitive("WrappedInterval")) {
    WrappedIntervalDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SplitWrapped") ||
      domSpec.equals_insensitive("SplitWrappedInterval")) {
    SplitWrappedIntervalDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("KnownBits") ||
      domSpec.equals_insensitive("TNum")) {
    KnownBitsDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SplitWrappedKnownBits")) {
    ReducedSplitWrappedKnownBitsDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Congruence")) {
    CongruenceDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Gauge")) {
    GaugeDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("GaugeCongruence")) {
    GaugeDomain iDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<GaugeDomain> dom(iDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("GaugeSplitWrapped")) {
    GaugeDomain gDom(nullptr, aa, oracle);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    GaugeSplitWrappedDomain dom(gDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("IntervalCongruence")) {
    IntervalDomain iDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<IntervalDomain> dom(iDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("WrappedCongruence")) {
    WrappedIntervalDomain wDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<WrappedIntervalDomain> dom(wDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SplitWrappedCongruence")) {
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    SplitWrappedCongruenceDomain dom(swDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("OctagonCongruence")) {
    OctagonDomain oDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<OctagonDomain> dom(oDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("OctagonSplitWrapped")) {
    OctagonDomain oDom(nullptr, aa, oracle);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    OctagonSplitWrappedDomain dom(oDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedOctagonSplitWrapped")) {
    PackedOctagonDomain poDom(nullptr, aa, oracle);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    PackedOctagonSplitWrappedDomain dom(poDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("OctagonSplitWrappedKnownBits")) {
    OctagonDomain oDom(nullptr, aa, oracle);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa, oracle);
    OctagonSplitWrappedKnownBitsDomain dom(oDom, swkbDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedOctagonSplitWrappedKnownBits")) {
    PackedOctagonDomain poDom(nullptr, aa, oracle);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa, oracle);
    PackedOctagonSplitWrappedKnownBitsDomain dom(poDom, swkbDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Sign")) {
    SignDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SignExplicitValue")) {
    ReducedSignExplicitValueDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("TermSplitWrapped")) {
    EqDomain eqDom(nullptr, aa, oracle);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    TermNumericDomain<SplitWrappedIntervalDomain> dom(eqDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PartitionedInterval")) {
    IntervalDomain iDom(nullptr, aa, oracle);
    PartitioningDomain<Transition, IntervalDomain> dom(iDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PartitionedSplitWrapped")) {
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    PartitioningDomain<Transition, SplitWrappedIntervalDomain> dom(swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("MemoryPackedOctagon")) {
    PackedOctagonDomain poDom(nullptr, aa, oracle);
    MemoryValueDomain<PackedOctagonDomain> dom(std::move(poDom), oracle, aa);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Uninitialized")) {
    UninitializedDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Lifetime")) {
    LifetimeDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Eq")) {
    EqDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("ExplicitValue")) {
    ExplicitValueDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  throw std::invalid_argument(
      "Unsupported native domain for property checking: '" + domSpec.str() +
      "'. Supported: Interval, Octagon, PackedOctagon, Wrapped, SplitWrapped, "
      "SplitWrappedInterval, KnownBits, TNum, SplitWrappedKnownBits, "
      "SplitWrappedCongruence, Congruence, Gauge, GaugeCongruence, "
      "GaugeSplitWrapped, IntervalCongruence, WrappedCongruence, "
      "OctagonCongruence, OctagonSplitWrapped, PackedOctagonSplitWrapped, "
      "OctagonSplitWrappedKnownBits, PackedOctagonSplitWrappedKnownBits, "
      "Sign, SignExplicitValue, TermSplitWrapped, PartitionedInterval, "
      "PartitionedSplitWrapped, MemoryPackedOctagon, Uninitialized, Lifetime, "
      "Eq, ExplicitValue.");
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

  std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
  std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
  if (isAliasAnalysisEnabled(options.aliasAnalysis)) {
    aa = symabs_ai::createVerificationAliasAnalysis(
        const_cast<llvm::Module &>(M), options.aliasAnalysis);
    oracle = std::make_unique<symabs_ai::HeapRegionOracle>(M, aa.get());
  }

  return dispatchNativePropertyChecks(M, entry, &F, properties, false, aa.get(),
                                      oracle.get(), options);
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

  std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
  std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
  if (isAliasAnalysisEnabled(ipOpts.aliasAnalysis)) {
    aa = symabs_ai::createVerificationAliasAnalysis(
        const_cast<llvm::Module &>(M), ipOpts.aliasAnalysis);
    oracle = std::make_unique<symabs_ai::HeapRegionOracle>(M, aa.get());
  }

  return dispatchNativePropertyChecks(M, entryFunctions, filterFunction,
                                      properties, true, aa.get(), oracle.get(),
                                      ipOpts);
}
