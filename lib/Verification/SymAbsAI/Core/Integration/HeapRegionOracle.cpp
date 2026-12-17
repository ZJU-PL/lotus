//===-- HeapRegionOracle.cpp - Unified pointer/heap region oracle ---------===//

#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/SeaDsaMapping.h"

#include "Alias/InclusionBased/SparrowAA/AndersenAA.h"
#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Alias/Infrastructure/Spec/AliasSpecManager.h"
#include "Alias/UnificationBased/seadsa/AllocWrapInfo.hh"
#include "Alias/UnificationBased/seadsa/CallSite.hh"
#include "Alias/UnificationBased/seadsa/CompleteCallGraph.hh"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "Alias/UnificationBased/seadsa/Graph.hh"
#include "Alias/UnificationBased/seadsa/Mapper.hh"

#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SCCIterator.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/CallGraph.h>
#include <llvm/Analysis/MemoryBuiltins.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/Error.h>

namespace symabs_ai {
namespace {

using namespace llvm;

bool intersectHalfOpen(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
  return a0 < b1 && b0 < a1;
}

// Keep exact ranges for fixed lengths and use a whole-object key for a
// variable length. A zero-length intrinsic cannot touch either operand.
std::optional<uint64_t> memoryLength(const MemIntrinsic &mem) {
  if (const auto *n = dyn_cast<ConstantInt>(mem.getLength()))
    if (n->getValue().getActiveBits() <= 63)
      return n->getZExtValue();
  return std::nullopt;
}

std::optional<uint64_t> uniformSetSize(const seadsa::Graph::Set &types,
                                       const DataLayout &dl) {
  if (types.isEmpty())
    return std::nullopt;
  auto it = types.begin();
  const Type *t0 = *it;
  if (!t0 || !t0->isSized())
    return std::nullopt;
  const TypeSize ts0 = dl.getTypeStoreSize(const_cast<Type *>(t0));
  if (ts0.isScalable())
    return std::nullopt;
  const uint64_t sz = ts0.getFixedSize();
  ++it;
  for (; it != types.end(); ++it) {
    const Type *t = *it;
    if (!t || !t->isSized())
      return std::nullopt;
    const TypeSize ts = dl.getTypeStoreSize(const_cast<Type *>(t));
    if (ts.isScalable() || ts.getFixedSize() != sz)
      return std::nullopt;
  }
  return sz;
}

bool hasOverlappingAccessedTypes(const seadsa::Node *n, unsigned off,
                                 uint64_t accessBytes, const DataLayout &dl) {
  if (!n || accessBytes == 0)
    return true;
  if (n->hasAccessedType(off)) {
    auto s = uniformSetSize(n->getAccessedType(off), dl);
    if (!s.has_value() || *s != accessBytes)
      return true;
  }
  const uint64_t a0 = off;
  const uint64_t a1 = a0 + accessBytes;
  for (const auto &kv : n->types()) {
    const unsigned o2 = kv.first;
    if (o2 == off)
      continue;
    auto s2 = uniformSetSize(kv.second, dl);
    if (!s2.has_value() || *s2 == 0)
      return true;
    if (intersectHalfOpen(a0, a1, o2, static_cast<uint64_t>(o2) + *s2))
      return true;
  }
  return false;
}

struct RootedPointer {
  const Value *base = nullptr;
  int64_t offset = 0;
  bool hasConstOffset = true;
};

RootedPointer peelPointerRoot(const Value *v, const DataLayout &dl) {
  RootedPointer res;
  if (!v) {
    res.hasConstOffset = false;
    return res;
  }
  const Value *cur = v;
  SmallPtrSet<const Value *, 8> seen;
  while (cur && seen.insert(cur).second) {
    if (const auto *BC = dyn_cast<BitCastOperator>(cur)) {
      cur = BC->getOperand(0);
      continue;
    }
    if (const auto *ASC = dyn_cast<AddrSpaceCastOperator>(cur)) {
      cur = ASC->getOperand(0);
      continue;
    }
    if (const auto *GEP = dyn_cast<GEPOperator>(cur)) {
      APInt off(dl.getIndexSizeInBits(GEP->getPointerAddressSpace()), 0);
      if (res.hasConstOffset && GEP->accumulateConstantOffset(dl, off) &&
          off.isSignedIntN(63)) {
        const __int128 sum = static_cast<__int128>(res.offset) +
                             static_cast<__int128>(off.getSExtValue());
        if (sum >= std::numeric_limits<int64_t>::min() &&
            sum <= std::numeric_limits<int64_t>::max()) {
          res.offset = static_cast<int64_t>(sum);
        } else {
          res.hasConstOffset = false;
        }
      } else {
        res.hasConstOffset = false;
      }
      cur = GEP->getPointerOperand();
      continue;
    }
    break;
  }
  res.base = cur;
  return res;
}

bool isLifetimeOrDbgIntrinsic(const Instruction *I) {
  const auto *II = dyn_cast<IntrinsicInst>(I);
  if (!II)
    return false;
  switch (II->getIntrinsicID()) {
  case Intrinsic::lifetime_start:
  case Intrinsic::lifetime_end:
  case Intrinsic::invariant_start:
  case Intrinsic::invariant_end:
  case Intrinsic::dbg_declare:
  case Intrinsic::dbg_value:
  case Intrinsic::dbg_label:
  case Intrinsic::dbg_addr:
    return true;
  default:
    return false;
  }
}

bool hasOnlyDirectLoadStoreUses(const Value *V) {
  if (!V)
    return false;
  SmallVector<const Value *, 16> work;
  SmallPtrSet<const Value *, 32> seen;
  work.push_back(V);
  seen.insert(V);
  while (!work.empty()) {
    const Value *cur = work.pop_back_val();
    for (const User *U : cur->users()) {
      if (isa<LoadInst>(U))
        continue;
      if (const auto *SI = dyn_cast<StoreInst>(U)) {
        // Storing pointer value escapes its address.
        if (SI->getValueOperand() == cur)
          return false;
        continue;
      }
      if (isa<ICmpInst>(U) || isa<PHINode>(U) || isa<SelectInst>(U)) {
        if (isa<ICmpInst>(U))
          continue;
        if (seen.insert(U).second)
          work.push_back(U);
        continue;
      }
      if (const auto *GEP = dyn_cast<GEPOperator>(U)) {
        if (!isa<Instruction>(GEP) && !isa<ConstantExpr>(GEP))
          return false;
        if (seen.insert(U).second)
          work.push_back(U);
        continue;
      }
      if (isa<BitCastOperator>(U) || isa<AddrSpaceCastOperator>(U)) {
        if (seen.insert(U).second)
          work.push_back(U);
        continue;
      }
      if (const auto *I = dyn_cast<Instruction>(U)) {
        if (isLifetimeOrDbgIntrinsic(I))
          continue;
      }
      if (isa<ConstantExpr>(U))
        return false;
      return false;
    }
  }
  return true;
}

// SeaDSA can unify the *containers* of two pointers on a byte copy. A stack
// slot used only through direct accesses and memory intrinsics nevertheless
// has its own storage. Do not split nodes if even one access can come through
// a merged pointer (PHI/select), an escaping address, or a dynamic offset.
bool isIsolatedCopySlot(const AllocaInst &slot) {
  if (!slot.isStaticAlloca() || !slot.getAllocatedType()->isPointerTy() ||
      slot.isArrayAllocation())
    return false;
  SmallVector<const Value *, 8> todo{&slot};
  bool copied = false;
  while (!todo.empty()) {
    const auto *ptr = todo.pop_back_val();
    for (const auto *user : ptr->users()) {
      if (isa<BitCastInst>(user)) {
        todo.push_back(user);
      } else if (const auto *gep = dyn_cast<GetElementPtrInst>(user)) {
        if (!gep->hasAllZeroIndices())
          return false;
        todo.push_back(user);
      } else if (const auto *store = dyn_cast<StoreInst>(user)) {
        if (store->getValueOperand() == ptr || !store->isSimple())
          return false;
      } else if (const auto *load = dyn_cast<LoadInst>(user)) {
        if (!load->isSimple())
          return false;
      } else if (isa<MemIntrinsic>(user)) {
        copied = true;
      } else if (!isa<Instruction>(user) ||
                 !isLifetimeOrDbgIntrinsic(cast<Instruction>(user))) {
        return false;
      }
    }
  }
  return copied;
}

std::optional<int64_t>
getUniqueSiteOffsetInGraph(seadsa::Graph &G, const Value *site,
                           const seadsa::Node *expectedNode) {
  if (!site || !expectedNode)
    return std::nullopt;
  const auto *sc = G.findCell(*site);
  if (!sc || sc->isNull() || sc->getNode() != expectedNode)
    return std::nullopt;
  return static_cast<int64_t>(sc->getOffset());
}

std::optional<uint64_t>
getFixedTypeAllocBytes(const Type *ty, const DataLayout &dl) {
  if (!ty || !ty->isSized())
    return std::nullopt;
  const TypeSize ts = dl.getTypeAllocSize(const_cast<Type *>(ty));
  if (ts.isScalable())
    return std::nullopt;
  return ts.getFixedSize();
}

bool isKnownPosixExternalGlobal(StringRef name) {
  return name == "optind" || name == "optarg" || name == "optopt" ||
         name == "opterr";
}

bool isVerificationNoEffectHelper(StringRef name) {
  if (name.empty())
    return false;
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

bool functionMayAllocateExternally(const Function *F,
                                   const seadsa::AllocWrapInfo *awi,
                                   const lotus::alias::AliasSpecManager *specs);
bool calleeIsCallocLike(const Function *F, const CallBase &,
                        const TargetLibraryInfo *tli,
                        const lotus::alias::AliasSpecManager *specs);
bool calleeIsReallocator(const Function *F,
                         const lotus::alias::AliasSpecManager *specs);

struct DefinedAllocWrapperInfo {
  enum class SizeKind { None, ConstBytes, ArgBytes, ArgProduct };
  bool valid = false;
  bool zeroInit = false;
  bool guaranteedNonNull = false;
  SizeKind sizeKind = SizeKind::None;
  uint64_t constOrScaleBytes = 0;
  unsigned arg0 = 0;
  unsigned arg1 = 0;
  SmallVector<const Function *, 4> wrapperFns;
};

struct ScalarOrigin {
  enum class Kind { Unknown, ConstU64, Arg };
  Kind kind = Kind::Unknown;
  uint64_t valOrIdx = 0;
};

DefinedAllocWrapperInfo inspectDefinedAllocWrapper(
    const Function *F, const DataLayout &dl, const TargetLibraryInfo *tli,
    const lotus::alias::AliasSpecManager *specs,
    const seadsa::AllocWrapInfo *awi, unsigned depth = 0) {
  DefinedAllocWrapperInfo info;
  if (!F || F->isDeclaration() || F->empty() || depth > 3)
    return info;
  if (!F->getReturnType()->isPointerTy())
    return info;

  unsigned instCount = 0;
  SmallVector<const BasicBlock *, 4> retBlocks;
  for (const BasicBlock &BB : *F) {
    for (const Instruction &I : BB) {
      if (++instCount > 128)
        return info;
      if (isa<ReturnInst>(&I))
        retBlocks.push_back(&BB);
    }
  }
  if (retBlocks.empty())
    return info;

  SmallPtrSet<const BasicBlock *, 16> canReachReturn;
  SmallVector<const BasicBlock *, 16> work(retBlocks.begin(), retBlocks.end());
  for (const BasicBlock *RB : retBlocks)
    canReachReturn.insert(RB);
  while (!work.empty()) {
    const BasicBlock *cur = work.pop_back_val();
    for (const BasicBlock *pred : predecessors(cur)) {
      if (canReachReturn.insert(pred).second)
        work.push_back(pred);
    }
  }
  if (!canReachReturn.count(&F->getEntryBlock()))
    return info;

  // Map direct-only local stack slots (no GEP, no escaping use, unique/equal
  // stored source) so -O0 IR allocas for arguments/return ptrs are transparent.
  DenseMap<const AllocaInst *, const Value *> uniformAllocaVal;
  SmallPtrSet<const AllocaInst *, 8> localDirectAllocas;
  for (const BasicBlock &BB : *F) {
    for (const Instruction &I : BB) {
      const auto *AI = dyn_cast<AllocaInst>(&I);
      if (!AI || !hasOnlyDirectLoadStoreUses(AI))
        continue;
      bool simpleOnly = true;
      const Value *commonStored = nullptr;
      bool sawStore = false;
      for (const User *U : AI->users()) {
        if (isa<LoadInst>(U))
          continue;
        if (const auto *SI = dyn_cast<StoreInst>(U)) {
          if (SI->getPointerOperand()->stripPointerCasts() == AI) {
            const Value *sv = SI->getValueOperand()->stripPointerCasts();
            if (!sawStore) {
              commonStored = sv;
              sawStore = true;
            } else if (commonStored != sv) {
              commonStored = nullptr;
            }
            continue;
          }
          simpleOnly = false;
          break;
        }
        if (const auto *BC = dyn_cast<BitCastOperator>(U)) {
          for (const User *BU : BC->users()) {
            if (!isa<LoadInst>(BU) && !isa<StoreInst>(BU) &&
                !(isa<Instruction>(BU) &&
                  isLifetimeOrDbgIntrinsic(cast<Instruction>(BU)))) {
              simpleOnly = false;
              break;
            }
          }
          if (!simpleOnly)
            break;
          continue;
        }
        if (const auto *UI = dyn_cast<Instruction>(U)) {
          if (isLifetimeOrDbgIntrinsic(UI))
            continue;
        }
        simpleOnly = false;
        break;
      }
      if (simpleOnly) {
        localDirectAllocas.insert(AI);
        if (sawStore && commonStored)
          uniformAllocaVal[AI] = commonStored;
      }
    }
  }

  const CallBase *allocCB = nullptr;
  DefinedAllocWrapperInfo subWrapperInfo;
  bool allocIsSubWrapper = false;
  SmallVector<const MemSetInst *, 4> memsets;

  for (const BasicBlock &BB : *F) {
    if (!canReachReturn.count(&BB))
      continue;
    for (const Instruction &I : BB) {
      if (isa<AtomicRMWInst>(&I) || isa<AtomicCmpXchgInst>(&I) ||
          isa<MemTransferInst>(&I) || isa<IntToPtrInst>(&I) ||
          isa<PtrToIntInst>(&I) || isa<InvokeInst>(&I)) {
        return info;
      }
      if (const auto *SI = dyn_cast<StoreInst>(&I)) {
        const Value *dst = SI->getPointerOperand()->stripPointerCasts();
        const auto *AI = dyn_cast<AllocaInst>(dst);
        if (!AI || !localDirectAllocas.count(AI))
          return info;
        continue;
      }
      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        if (isLifetimeOrDbgIntrinsic(CB) || isVerificationNoEffectHelper(
                CB->getCalledFunction() ? CB->getCalledFunction()->getName()
                                        : StringRef())) {
          continue;
        }
        if (const auto *MSI = dyn_cast<MemSetInst>(CB)) {
          memsets.push_back(MSI);
          continue;
        }
        if (CB->isInlineAsm())
          return info;
        const Value *op = CB->getCalledOperand()
                              ? CB->getCalledOperand()->stripPointerCasts()
                              : nullptr;
        const auto *callee = dyn_cast_or_null<Function>(op);
        if (!callee || callee == F)
          return info;
        const bool isLeafAlloc =
            (tli && llvm::isAllocationFn(CB, tli) &&
             !calleeIsReallocator(callee, specs)) ||
            (callee->isDeclaration() &&
             functionMayAllocateExternally(callee, awi, specs) &&
             !calleeIsReallocator(callee, specs));
        if (isLeafAlloc) {
          if (allocCB)
            return info;
          allocCB = CB;
          continue;
        }
        if (!callee->isDeclaration() && !callee->empty()) {
          DefinedAllocWrapperInfo nested =
              inspectDefinedAllocWrapper(callee, dl, tli, specs, awi, depth + 1);
          if (nested.valid) {
            if (allocCB)
              return info;
            allocCB = CB;
            allocIsSubWrapper = true;
            subWrapperInfo = nested;
            continue;
          }
        }
        if (CB->doesNotAccessMemory())
          continue;
        return info;
      }
    }
  }

  if (!allocCB || !allocCB->getType()->isPointerTy())
    return info;

  auto tracesOnlyToAlloc = [&](const Value *startV) -> bool {
    SmallVector<const Value *, 8> q;
    SmallPtrSet<const Value *, 16> seen;
    q.push_back(startV);
    while (!q.empty()) {
      const Value *v = q.pop_back_val();
      if (!v)
        return false;
      v = v->stripPointerCasts();
      if (!seen.insert(v).second)
        continue;
      if (v == allocCB)
        continue;
      if (const auto *LI = dyn_cast<LoadInst>(v)) {
        const auto *AI =
            dyn_cast<AllocaInst>(LI->getPointerOperand()->stripPointerCasts());
        if (!AI)
          return false;
        auto it = uniformAllocaVal.find(AI);
        if (it == uniformAllocaVal.end() || !it->second)
          return false;
        q.push_back(it->second);
        continue;
      }
      if (const auto *PN = dyn_cast<PHINode>(v)) {
        if (PN->getNumIncomingValues() == 0)
          return false;
        for (const Value *inc : PN->incoming_values())
          q.push_back(inc);
        continue;
      }
      if (const auto *Sel = dyn_cast<SelectInst>(v)) {
        q.push_back(Sel->getTrueValue());
        q.push_back(Sel->getFalseValue());
        continue;
      }
      return false;
    }
    return true;
  };

  for (const BasicBlock *RB : retBlocks) {
    const auto *RI = cast<ReturnInst>(RB->getTerminator());
    if (RI->getNumOperands() == 0 || !tracesOnlyToAlloc(RI->getReturnValue()))
      return info;
  }

  const Value *calleeOp = allocCB->getCalledOperand()
                              ? allocCB->getCalledOperand()->stripPointerCasts()
                              : nullptr;
  const auto *allocCallee = dyn_cast<Function>(calleeOp);

  auto traceScalar = [&](const Value *startV) -> ScalarOrigin {
    const Value *cur = startV;
    SmallPtrSet<const Value *, 8> seen;
    while (cur && seen.insert(cur).second) {
      if (const auto *CI = dyn_cast<ConstantInt>(cur)) {
        if (CI->getValue().isNonNegative() &&
            CI->getValue().getActiveBits() <= 63) {
          return {ScalarOrigin::Kind::ConstU64, CI->getZExtValue()};
        }
        return {};
      }
      if (const auto *Arg = dyn_cast<Argument>(cur)) {
        return {ScalarOrigin::Kind::Arg, Arg->getArgNo()};
      }
      if (const auto *ZE = dyn_cast<ZExtInst>(cur)) {
        cur = ZE->getOperand(0);
        continue;
      }
      if (const auto *SE = dyn_cast<SExtInst>(cur)) {
        cur = SE->getOperand(0);
        continue;
      }
      if (const auto *LI = dyn_cast<LoadInst>(cur)) {
        const auto *AI =
            dyn_cast<AllocaInst>(LI->getPointerOperand()->stripPointerCasts());
        if (!AI)
          return {};
        auto it = uniformAllocaVal.find(AI);
        if (it == uniformAllocaVal.end() || !it->second)
          return {};
        cur = it->second;
        continue;
      }
      break;
    }
    return {};
  };

  auto combineMulOrigins = [&](const ScalarOrigin &a, const ScalarOrigin &b,
                               DefinedAllocWrapperInfo &outInfo) {
    if (a.kind == ScalarOrigin::Kind::ConstU64 &&
        b.kind == ScalarOrigin::Kind::ConstU64) {
      if (a.valOrIdx <= (uint64_t{1} << 31) &&
          b.valOrIdx <= (uint64_t{1} << 31)) {
        outInfo.sizeKind = DefinedAllocWrapperInfo::SizeKind::ConstBytes;
        outInfo.constOrScaleBytes = a.valOrIdx * b.valOrIdx;
      }
    } else if (a.kind == ScalarOrigin::Kind::Arg &&
               b.kind == ScalarOrigin::Kind::ConstU64) {
      outInfo.sizeKind = DefinedAllocWrapperInfo::SizeKind::ArgBytes;
      outInfo.arg0 = static_cast<unsigned>(a.valOrIdx);
      outInfo.constOrScaleBytes = b.valOrIdx;
    } else if (b.kind == ScalarOrigin::Kind::Arg &&
               a.kind == ScalarOrigin::Kind::ConstU64) {
      outInfo.sizeKind = DefinedAllocWrapperInfo::SizeKind::ArgBytes;
      outInfo.arg0 = static_cast<unsigned>(b.valOrIdx);
      outInfo.constOrScaleBytes = a.valOrIdx;
    } else if (a.kind == ScalarOrigin::Kind::Arg &&
               b.kind == ScalarOrigin::Kind::Arg) {
      outInfo.sizeKind = DefinedAllocWrapperInfo::SizeKind::ArgProduct;
      outInfo.arg0 = static_cast<unsigned>(a.valOrIdx);
      outInfo.arg1 = static_cast<unsigned>(b.valOrIdx);
    }
  };

  if (allocIsSubWrapper) {
    info.zeroInit = subWrapperInfo.zeroInit;
    info.wrapperFns.append(subWrapperInfo.wrapperFns.begin(),
                           subWrapperInfo.wrapperFns.end());
    switch (subWrapperInfo.sizeKind) {
    case DefinedAllocWrapperInfo::SizeKind::None:
      break;
    case DefinedAllocWrapperInfo::SizeKind::ConstBytes:
      info.sizeKind = DefinedAllocWrapperInfo::SizeKind::ConstBytes;
      info.constOrScaleBytes = subWrapperInfo.constOrScaleBytes;
      break;
    case DefinedAllocWrapperInfo::SizeKind::ArgBytes:
      if (subWrapperInfo.arg0 < allocCB->arg_size()) {
        ScalarOrigin s = traceScalar(allocCB->getArgOperand(subWrapperInfo.arg0));
        if (s.kind == ScalarOrigin::Kind::ConstU64 &&
            (subWrapperInfo.constOrScaleBytes == 0 ||
             s.valOrIdx <=
                 std::numeric_limits<uint64_t>::max() /
                     subWrapperInfo.constOrScaleBytes)) {
          info.sizeKind = DefinedAllocWrapperInfo::SizeKind::ConstBytes;
          info.constOrScaleBytes = s.valOrIdx * subWrapperInfo.constOrScaleBytes;
        } else if (s.kind == ScalarOrigin::Kind::Arg) {
          info.sizeKind = DefinedAllocWrapperInfo::SizeKind::ArgBytes;
          info.arg0 = static_cast<unsigned>(s.valOrIdx);
          info.constOrScaleBytes = subWrapperInfo.constOrScaleBytes;
        }
      }
      break;
    case DefinedAllocWrapperInfo::SizeKind::ArgProduct:
      if (subWrapperInfo.arg0 < allocCB->arg_size() &&
          subWrapperInfo.arg1 < allocCB->arg_size()) {
        ScalarOrigin s0 = traceScalar(allocCB->getArgOperand(subWrapperInfo.arg0));
        ScalarOrigin s1 = traceScalar(allocCB->getArgOperand(subWrapperInfo.arg1));
        combineMulOrigins(s0, s1, info);
      }
      break;
    }
  } else if (allocCallee) {
    info.zeroInit = calleeIsCallocLike(allocCallee, *allocCB, tli, specs);
    StringRef aname = allocCallee->getName();
    bool isTwoArgCalloc = (aname == "calloc");
    if (!isTwoArgCalloc && tli) {
      LibFunc lf;
      if (tli->getLibFunc(*allocCallee, lf) && lf == LibFunc_calloc)
        isTwoArgCalloc = true;
    }
    if (isTwoArgCalloc && allocCB->arg_size() >= 2) {
      ScalarOrigin s0 = traceScalar(allocCB->getArgOperand(0));
      ScalarOrigin s1 = traceScalar(allocCB->getArgOperand(1));
      combineMulOrigins(s0, s1, info);
    } else {
      const Value *szArg = nullptr;
      if (aname == "malloc" && allocCB->arg_size() >= 1)
        szArg = allocCB->getArgOperand(0);
      else if (aname == "aligned_alloc" && allocCB->arg_size() >= 2)
        szArg = allocCB->getArgOperand(1);
      else if (specs && specs->isAllocator(allocCallee)) {
        if (auto ai = specs->getAllocatorInfo(allocCallee);
            ai && ai->returnsPointer && ai->sizeArgIndex >= 0 &&
            static_cast<unsigned>(ai->sizeArgIndex) < allocCB->arg_size()) {
          szArg = allocCB->getArgOperand(static_cast<unsigned>(ai->sizeArgIndex));
        }
      }
      if (szArg) {
        if (const auto *BO = dyn_cast<BinaryOperator>(szArg);
            BO && BO->getOpcode() == Instruction::Mul) {
          combineMulOrigins(traceScalar(BO->getOperand(0)),
                            traceScalar(BO->getOperand(1)), info);
        } else {
          ScalarOrigin s = traceScalar(szArg);
          if (s.kind == ScalarOrigin::Kind::ConstU64) {
            info.sizeKind = DefinedAllocWrapperInfo::SizeKind::ConstBytes;
            info.constOrScaleBytes = s.valOrIdx;
          } else if (s.kind == ScalarOrigin::Kind::Arg) {
            info.sizeKind = DefinedAllocWrapperInfo::SizeKind::ArgBytes;
            info.arg0 = static_cast<unsigned>(s.valOrIdx);
            info.constOrScaleBytes = 1;
          }
        }
      }
    }
  }

  // Validate memsets: must target allocCB and match size if proving zero-init.
  for (const MemSetInst *MSI : memsets) {
    if (!tracesOnlyToAlloc(MSI->getRawDest()))
      return info;
    if (const auto *ValC = dyn_cast<ConstantInt>(MSI->getValue());
        ValC && ValC->isZero() && !info.zeroInit &&
        info.sizeKind != DefinedAllocWrapperInfo::SizeKind::None) {
      ScalarOrigin msLen = traceScalar(MSI->getLength());
      if (info.sizeKind == DefinedAllocWrapperInfo::SizeKind::ConstBytes &&
          msLen.kind == ScalarOrigin::Kind::ConstU64 &&
          msLen.valOrIdx == info.constOrScaleBytes) {
        info.zeroInit = true;
      } else if (info.sizeKind == DefinedAllocWrapperInfo::SizeKind::ArgBytes &&
                 info.constOrScaleBytes == 1 &&
                 msLen.kind == ScalarOrigin::Kind::Arg &&
                 msLen.valOrIdx == info.arg0) {
        info.zeroInit = true;
      }
    }
  }

  // Prove guaranteedNonNull if return attr / sub-wrapper is nonnull OR every
  // CFG path from allocCB's block to ReturnInst traverses a != null check edge.
  if (F->hasRetAttribute(Attribute::NonNull) ||
      F->getAttributes().getRetDereferenceableBytes() > 0 ||
      allocCB->hasRetAttr(Attribute::NonNull) ||
      allocCB->getRetDereferenceableBytes() > 0 ||
      (allocIsSubWrapper && subWrapperInfo.guaranteedNonNull)) {
    info.guaranteedNonNull = true;
  } else {
    auto edgeProvesNonNull = [&](const BasicBlock *U,
                                 const BasicBlock *V) -> bool {
      const auto *BI = dyn_cast<BranchInst>(U->getTerminator());
      if (!BI || !BI->isConditional() || BI->getNumSuccessors() != 2 ||
          BI->getSuccessor(0) == BI->getSuccessor(1)) {
        return false;
      }
      bool wantTrue = (BI->getSuccessor(0) == V);
      const Value *cond = BI->getCondition();
      while (const auto *BO = dyn_cast<BinaryOperator>(cond)) {
        if (BO->getOpcode() == Instruction::Xor) {
          if (const auto *C1 = dyn_cast<ConstantInt>(BO->getOperand(1));
              C1 && C1->isOne()) {
            wantTrue = !wantTrue;
            cond = BO->getOperand(0);
            continue;
          }
          if (const auto *C0 = dyn_cast<ConstantInt>(BO->getOperand(0));
              C0 && C0->isOne()) {
            wantTrue = !wantTrue;
            cond = BO->getOperand(1);
            continue;
          }
        }
        break;
      }
      const auto *CI = dyn_cast<ICmpInst>(cond);
      if (!CI)
        return false;
      CmpInst::Predicate pred = wantTrue ? CI->getPredicate()
                                         : CI->getInversePredicate();
      if (pred != CmpInst::ICMP_NE)
        return false;
      const Value *lhs = CI->getOperand(0)->stripPointerCasts();
      const Value *rhs = CI->getOperand(1)->stripPointerCasts();
      if (isa<ConstantPointerNull>(rhs) && tracesOnlyToAlloc(lhs))
        return true;
      if (isa<ConstantPointerNull>(lhs) && tracesOnlyToAlloc(rhs))
        return true;
      return false;
    };

    SmallPtrSet<const BasicBlock *, 16> unguarded;
    SmallVector<const BasicBlock *, 16> bfs;
    const BasicBlock *startBB = allocCB->getParent();
    unguarded.insert(startBB);
    bfs.push_back(startBB);
    bool reachedRetWithoutGuard = false;
    while (!bfs.empty()) {
      const BasicBlock *u = bfs.pop_back_val();
      if (isa<ReturnInst>(u->getTerminator())) {
        reachedRetWithoutGuard = true;
        break;
      }
      for (const BasicBlock *v : successors(u)) {
        if (!canReachReturn.count(v) || edgeProvesNonNull(u, v))
          continue;
        if (unguarded.insert(v).second)
          bfs.push_back(v);
      }
    }
    info.guaranteedNonNull = !reachedRetWithoutGuard;
  }

  info.wrapperFns.push_back(F);
  info.valid = true;
  return info;
}

std::optional<uint64_t>
evaluateWrapperAllocSize(const CallBase &CB,
                         const DefinedAllocWrapperInfo &wi) {
  if (!wi.valid)
    return std::nullopt;
  auto getArgU64 = [&](unsigned idx) -> std::optional<uint64_t> {
    if (idx >= CB.arg_size())
      return std::nullopt;
    const auto *CI = dyn_cast<ConstantInt>(CB.getArgOperand(idx));
    if (!CI || !CI->getValue().isNonNegative() ||
        CI->getValue().getActiveBits() > 63)
      return std::nullopt;
    return CI->getZExtValue();
  };
  switch (wi.sizeKind) {
  case DefinedAllocWrapperInfo::SizeKind::None:
    return std::nullopt;
  case DefinedAllocWrapperInfo::SizeKind::ConstBytes:
    return wi.constOrScaleBytes;
  case DefinedAllocWrapperInfo::SizeKind::ArgBytes: {
    auto a = getArgU64(wi.arg0);
    if (!a)
      return std::nullopt;
    if (wi.constOrScaleBytes == 0)
      return uint64_t{0};
    if (*a > std::numeric_limits<uint64_t>::max() / wi.constOrScaleBytes)
      return std::nullopt;
    return (*a) * wi.constOrScaleBytes;
  }
  case DefinedAllocWrapperInfo::SizeKind::ArgProduct: {
    auto a0 = getArgU64(wi.arg0);
    auto a1 = getArgU64(wi.arg1);
    if (!a0 || !a1)
      return std::nullopt;
    if (*a0 == 0 || *a1 == 0)
      return uint64_t{0};
    if (*a0 > std::numeric_limits<uint64_t>::max() / *a1)
      return std::nullopt;
    return (*a0) * (*a1);
  }
  }
  return std::nullopt;
}

std::optional<uint64_t> getConstantAllocationSize(
    const Value *site, const DataLayout &dl, const TargetLibraryInfo *tli,
    const lotus::alias::AliasSpecManager *specs,
    const seadsa::AllocWrapInfo *awi = nullptr) {
  if (!site)
    return std::nullopt;
  if (const auto *AI = dyn_cast<AllocaInst>(site)) {
    auto elemSz = getFixedTypeAllocBytes(AI->getAllocatedType(), dl);
    if (!elemSz.has_value())
      return std::nullopt;
    if (!AI->isArrayAllocation())
      return *elemSz;
    if (const auto *CI = dyn_cast<ConstantInt>(AI->getArraySize())) {
      const APInt &count = CI->getValue();
      if (count.isNonNegative() && count.getActiveBits() <= 63) {
        const __int128 prod = static_cast<__int128>(*elemSz) *
                              static_cast<__int128>(count.getZExtValue());
        if (prod <= std::numeric_limits<uint64_t>::max())
          return static_cast<uint64_t>(prod);
      }
    }
    return std::nullopt;
  }
  if (const auto *GV = dyn_cast<GlobalVariable>(site)) {
    if (GV->isDeclaration())
      return std::nullopt;
    return getFixedTypeAllocBytes(GV->getValueType(), dl);
  }
  if (const auto *CB = dyn_cast<CallBase>(site)) {
    if (!CB->getType() || !CB->getType()->isPointerTy())
      return std::nullopt;
    uint64_t objSz = 0;
    if (tli && llvm::getObjectSize(CB, objSz, dl, tli))
      return objSz;
    const Value *op = CB->getCalledOperand()
                          ? CB->getCalledOperand()->stripPointerCasts()
                          : nullptr;
    const auto *callee = dyn_cast_or_null<Function>(op);
    if (!callee)
      return std::nullopt;
    const StringRef name = callee->getName();
    if ((name == "malloc" || name == "xmalloc" || name == "xzalloc") &&
        CB->arg_size() >= 1) {
      if (const auto *CI = dyn_cast<ConstantInt>(CB->getArgOperand(0))) {
        if (CI->getValue().isNonNegative() &&
            CI->getValue().getActiveBits() <= 63)
          return CI->getZExtValue();
      }
    } else if ((name == "realloc" || name == "xrealloc" || name == "reallocf" ||
                name == "aligned_alloc" || name == "memalign") &&
               CB->arg_size() >= 2) {
      if (const auto *CI = dyn_cast<ConstantInt>(CB->getArgOperand(1))) {
        if (CI->getValue().isNonNegative() &&
            CI->getValue().getActiveBits() <= 63)
          return CI->getZExtValue();
      }
    } else if ((name == "calloc" || name == "xcalloc") && CB->arg_size() >= 2) {
      const auto *nC = dyn_cast<ConstantInt>(CB->getArgOperand(0));
      const auto *sC = dyn_cast<ConstantInt>(CB->getArgOperand(1));
      if (nC && sC && nC->getValue().isNonNegative() &&
          sC->getValue().isNonNegative() &&
          nC->getValue().getActiveBits() <= 32 &&
          sC->getValue().getActiveBits() <= 32) {
        return nC->getZExtValue() * sC->getZExtValue();
      }
    } else if (name == "reallocarray" && CB->arg_size() >= 3) {
      const auto *nC = dyn_cast<ConstantInt>(CB->getArgOperand(1));
      const auto *sC = dyn_cast<ConstantInt>(CB->getArgOperand(2));
      if (nC && sC && nC->getValue().isNonNegative() &&
          sC->getValue().isNonNegative() &&
          nC->getValue().getActiveBits() <= 32 &&
          sC->getValue().getActiveBits() <= 32) {
        return nC->getZExtValue() * sC->getZExtValue();
      }
    } else if (specs && specs->isAllocator(callee)) {
      auto info = specs->getAllocatorInfo(callee);
      if (info && info->returnsPointer && info->sizeArgIndex >= 0 &&
          static_cast<unsigned>(info->sizeArgIndex) < CB->arg_size()) {
        if (const auto *CI =
                dyn_cast<ConstantInt>(CB->getArgOperand(info->sizeArgIndex))) {
          if (CI->getValue().isNonNegative() &&
              CI->getValue().getActiveBits() <= 63)
            return CI->getZExtValue();
        }
      }
    } else if (!callee->isDeclaration() && !callee->empty()) {
      DefinedAllocWrapperInfo wi =
          inspectDefinedAllocWrapper(callee, dl, tli, specs, awi);
      if (wi.valid)
        return evaluateWrapperAllocSize(*CB, wi);
    }
  }
  return std::nullopt;
}

bool extractBytesFromConstant(const Constant *C, const DataLayout &dl,
                              uint64_t offset, uint64_t size,
                              SmallVectorImpl<uint8_t> &out) {
  if (!C || size == 0)
    return false;
  Type *ty = C->getType();
  if (!ty || !ty->isSized())
    return false;
  const TypeSize allocTs = dl.getTypeAllocSize(ty);
  if (allocTs.isScalable())
    return false;
  const uint64_t totalSz = allocTs.getFixedSize();
  if (offset + size > totalSz)
    return false;

  if (isa<ConstantAggregateZero>(C)) {
    std::fill_n(out.begin(), size, 0);
    return true;
  }
  if (isa<UndefValue>(C))
    return false;

  if (const auto *CI = dyn_cast<ConstantInt>(C)) {
    const APInt &v = CI->getValue();
    const unsigned bw = v.getBitWidth();
    if (bw > 64 && (offset != 0 || size != (bw + 7) / 8))
      return false;
    const uint64_t byteLen = (bw + 7) / 8;
    if (offset + size > byteLen)
      return false;
    for (uint64_t i = 0; i < size; ++i) {
      const uint64_t bIdx =
          dl.isLittleEndian() ? (offset + i) : (byteLen - 1 - (offset + i));
      const unsigned loBit = static_cast<unsigned>(bIdx * 8);
      uint8_t byteVal = 0;
      if (loBit < bw) {
        const unsigned chunk = std::min<unsigned>(8, bw - loBit);
        byteVal = static_cast<uint8_t>(v.extractBits(chunk, loBit).getZExtValue());
      }
      out[i] = byteVal;
    }
    return true;
  }

  if (const auto *CDS = dyn_cast<ConstantDataSequential>(C)) {
    const uint64_t elemBytes = CDS->getElementByteSize();
    if (elemBytes == 0)
      return false;
    const uint64_t numElems = CDS->getNumElements();
    for (uint64_t i = 0; i < size; ++i) {
      const uint64_t pos = offset + i;
      const uint64_t idx = pos / elemBytes;
      const uint64_t inner = pos % elemBytes;
      if (idx >= numElems)
        return false;
      const Constant *elemC = CDS->getElementAsConstant(static_cast<unsigned>(idx));
      SmallVector<uint8_t, 8> tmp(1, 0);
      if (!extractBytesFromConstant(elemC, dl, inner, 1, tmp))
        return false;
      out[i] = tmp[0];
    }
    return true;
  }

  if (const auto *ST = dyn_cast<StructType>(ty)) {
    const auto *CS = dyn_cast<ConstantStruct>(C);
    if (!CS)
      return false;
    const StructLayout *SL = dl.getStructLayout(const_cast<StructType *>(ST));
    const unsigned firstElem = SL->getElementContainingOffset(offset);
    if (firstElem >= CS->getNumOperands())
      return false;
    const uint64_t elemOff = SL->getElementOffset(firstElem);
    const Constant *elemC = CS->getOperand(firstElem);
    auto elemSz = getFixedTypeAllocBytes(elemC->getType(), dl);
    if (!elemSz.has_value())
      return false;
    if (offset >= elemOff && offset + size <= elemOff + *elemSz) {
      return extractBytesFromConstant(elemC, dl, offset - elemOff, size, out);
    }
    return false;
  }

  if (const auto *AT = dyn_cast<ArrayType>(ty)) {
    const auto *CA = dyn_cast<ConstantArray>(C);
    if (!CA)
      return false;
    auto elemSz = getFixedTypeAllocBytes(AT->getElementType(), dl);
    if (!elemSz.has_value() || *elemSz == 0)
      return false;
    const uint64_t idx = offset / *elemSz;
    const uint64_t inner = offset % *elemSz;
    if (idx >= CA->getNumOperands())
      return false;
    if (inner + size <= *elemSz) {
      return extractBytesFromConstant(CA->getOperand(static_cast<unsigned>(idx)),
                                      dl, inner, size, out);
    }
    return false;
  }

  return false;
}

const Constant *findSubConstantAtExactOffset(const Constant *C,
                                             const DataLayout &dl,
                                             uint64_t offset, Type *expectedTy) {
  if (!C || !expectedTy || !C->getType()->isSized() ||
      !expectedTy->isSized())
    return nullptr;
  if (offset == 0 && C->getType() == expectedTy)
    return C;
  if (isa<ConstantAggregateZero>(C))
    return Constant::getNullValue(expectedTy);

  Type *ty = C->getType();
  if (const auto *ST = dyn_cast<StructType>(ty)) {
    const auto *CS = dyn_cast<ConstantStruct>(C);
    if (!CS)
      return nullptr;
    const StructLayout *SL = dl.getStructLayout(const_cast<StructType *>(ST));
    const unsigned elem = SL->getElementContainingOffset(offset);
    if (elem >= CS->getNumOperands())
      return nullptr;
    const uint64_t elemOff = SL->getElementOffset(elem);
    return findSubConstantAtExactOffset(CS->getOperand(elem), dl,
                                        offset - elemOff, expectedTy);
  }
  if (const auto *AT = dyn_cast<ArrayType>(ty)) {
    const auto *CA = dyn_cast<ConstantArray>(C);
    if (!CA)
      return nullptr;
    auto elemSz = getFixedTypeAllocBytes(AT->getElementType(), dl);
    if (!elemSz.has_value() || *elemSz == 0)
      return nullptr;
    const uint64_t idx = offset / *elemSz;
    if (idx >= CA->getNumOperands())
      return nullptr;
    return findSubConstantAtExactOffset(
        CA->getOperand(static_cast<unsigned>(idx)), dl, offset % *elemSz,
        expectedTy);
  }
  return nullptr;
}

bool functionMayAllocateExternally(const Function *F,
                                   const seadsa::AllocWrapInfo *awi,
                                   const lotus::alias::AliasSpecManager *specs) {
  if (!F || !F->getReturnType()->isPointerTy())
    return false;
  if (awi && awi->isAllocWrapper(*const_cast<Function *>(F)))
    return true;
  if (calleeIsReallocator(F, specs))
    return false;
  const StringRef name = F->getName();
  if (name == "xmalloc" || name == "xzalloc" || name == "xcalloc" ||
      name == "valloc" || name == "pvalloc" || name == "aligned_alloc" ||
      name == "memalign")
    return true;
  if (specs) {
    if (specs->isAllocator(F)) {
      auto info = specs->getAllocatorInfo(F);
      if (!info || info->returnsPointer)
        return true;
    }
    auto cats = specs->getCategories(F);
    if (cats.count(lotus::alias::FunctionCategory::Allocator)) {
      auto info = specs->getAllocatorInfo(F);
      if (!info || info->returnsPointer)
        return true;
    }
  }
  return false;
}

bool calleeIsCallocLike(const Function *F, const CallBase &,
                        const TargetLibraryInfo *tli,
                        const lotus::alias::AliasSpecManager *specs) {
  if (!F)
    return false;
  const StringRef name = F->getName();
  if (name == "calloc" || name == "xcalloc" || name == "xzalloc")
    return true;
  if (tli) {
    LibFunc lf;
    if (tli->getLibFunc(*F, lf) && lf == LibFunc_calloc)
      return true;
  }
  if (specs && specs->isAllocator(F)) {
    auto info = specs->getAllocatorInfo(F);
    if (info && info->initializesToZero)
      return true;
  }
  return false;
}

bool calleeIsReallocator(const Function *F,
                         const lotus::alias::AliasSpecManager *specs) {
  if (!F)
    return false;
  const StringRef name = F->getName();
  // Pure non-reallocating standard allocators (ptr.spec attaches COPY NULL to
  // calloc to model zero-init, which must not classify calloc as Reallocator).
  if (name == "calloc" || name == "malloc" || name == "aligned_alloc" ||
      name == "valloc" || name == "pvalloc") {
    return false;
  }
  if (name == "realloc" || name == "reallocf" || name == "reallocarray" ||
      name == "xrealloc" || name == "x2realloc" || name == "x2nrealloc") {
    return true;
  }
  if (specs &&
      specs->getCategories(F).count(lotus::alias::FunctionCategory::Reallocator))
    return true;
  return false;
}

} // namespace

HeapRegionOracle::HeapRegionOracle(const llvm::Module &M,
                                   lotus::AliasAnalysisWrapper *AA)
    : module_(M), dl_(M.getDataLayout()), aa_(AA) {
  if (aa_ && aa_->isInitialized()) {
    seadsa_ = aa_->getSeaDsaGlobalAnalysis();
    specs_ = aa_->getSpecManager();
  }
  if (!specs_) {
    ownedSpecs_ = std::make_unique<lotus::alias::AliasSpecManager>();
    ownedSpecs_->initialize(module_);
    specs_ = ownedSpecs_.get();
  }
  if (const GlobalVariable *ctors = module_.getGlobalVariable("llvm.global_ctors")) {
    if (!ctors->isDeclaration() && ctors->hasInitializer()) {
      if (const auto *CA = dyn_cast<ConstantArray>(ctors->getInitializer())) {
        hasGlobalCtors_ = CA->getNumOperands() > 0;
      } else if (!isa<ConstantAggregateZero>(ctors->getInitializer())) {
        hasGlobalCtors_ = true;
      }
    }
  }
  precomputeCallGraphCycles();
}

HeapRegionOracle::~HeapRegionOracle() = default;

void HeapRegionOracle::precomputeCallGraphCycles() {
  for (const Function &F : module_) {
    if (F.isDeclaration() || F.empty())
      continue;
    for (auto scc = scc_begin(const_cast<Function *>(&F)); !scc.isAtEnd();
         ++scc) {
      if (scc.hasCycle()) {
        for (const BasicBlock *BB : *scc)
          loopBlocks_[BB] = true;
      }
    }
  }

  std::unordered_map<const Function *, std::vector<const Function *>> edges;
  std::vector<const Function *> addrTakenDefined;
  for (const Function &F : module_) {
    if (!F.isDeclaration() && !F.empty() && F.hasAddressTaken())
      addrTakenDefined.push_back(&F);
  }
  for (const Function &F : module_) {
    if (F.isDeclaration() || F.empty())
      continue;
    auto &adj = edges[&F];
    for (const BasicBlock &BB : F) {
      for (const Instruction &I : BB) {
        const auto *CB = dyn_cast<CallBase>(&I);
        if (!CB || CB->isInlineAsm())
          continue;
        auto targets = resolveCallTargets(*CB);
        for (const Function *callee : targets.targets) {
          if (callee && !callee->isDeclaration() && !callee->empty())
            adj.push_back(callee);
        }
        if (!targets.isClosed) {
          for (const Function *cand : addrTakenDefined)
            adj.push_back(cand);
        }
      }
    }
  }

  // Tarjan SCC on function graph to detect all direct/indirect recursive funcs.
  unsigned index = 0;
  std::unordered_map<const Function *, unsigned> idxMap, lowMap;
  std::unordered_set<const Function *> onStack;
  std::vector<const Function *> stack;

  auto strongConnect = [&](auto &self, const Function *v) -> void {
    idxMap[v] = lowMap[v] = index++;
    stack.push_back(v);
    onStack.insert(v);
    auto it = edges.find(v);
    if (it != edges.end()) {
      for (const Function *w : it->second) {
        if (!idxMap.count(w)) {
          self(self, w);
          lowMap[v] = std::min(lowMap[v], lowMap[w]);
        } else if (onStack.count(w)) {
          lowMap[v] = std::min(lowMap[v], idxMap[w]);
        }
      }
    }
    if (lowMap[v] == idxMap[v]) {
      std::vector<const Function *> comp;
      while (true) {
        const Function *w = stack.back();
        stack.pop_back();
        onStack.erase(w);
        comp.push_back(w);
        if (w == v)
          break;
      }
      bool hasCycle = comp.size() > 1;
      if (!hasCycle && edges.count(v)) {
        for (const Function *w : edges[v]) {
          if (w == v) {
            hasCycle = true;
            break;
          }
        }
      }
      if (hasCycle) {
        for (const Function *fn : comp)
          recursiveFunctions_.insert(fn);
      }
    }
  };

  for (const Function &F : module_) {
    if (!F.isDeclaration() && !F.empty() && !idxMap.count(&F))
      strongConnect(strongConnect, &F);
  }
}

bool HeapRegionOracle::isBlockInLoop(const BasicBlock *bb) const {
  auto it = loopBlocks_.find(bb);
  return it != loopBlocks_.end() && it->second;
}

bool HeapRegionOracle::isFunctionRecursive(const Function *F) const {
  return F && recursiveFunctions_.count(F) != 0;
}

const HeapRegionOracle::SparrowEmptyArgState &
HeapRegionOracle::getSparrowEmptyArgState(const Function &F) const {
  std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
  auto it = sparrowEmptyArgs_.find(&F);
  if (it != sparrowEmptyArgs_.end() && it->second.initialized)
    return it->second;

  SparrowEmptyArgState &state = sparrowEmptyArgs_[&F];
  state.initialized = true;
  const AndersenAAResult *andersenAA =
      (aa_ && aa_->isInitialized()) ? aa_->getAndersenAA() : nullptr;
  if (!andersenAA)
    return state;

  const Andersen &anders = andersenAA->getAndersen();
  for (const Argument &A : F.args()) {
    if (!A.getType() || !A.getType()->isPointerTy())
      continue;
    Andersen::PointsToInfo info;
    if (!anders.getPointsToInfo(&A, info) ||
        (info.targets.empty() && !info.containsNull && !info.containsUniversal &&
         !info.containsUnidentified)) {
      state.hasEmptyArg = true;
      state.emptyArgs.insert(&A);
    }
  }
  if (!state.hasEmptyArg)
    return state;

  auto exprMayUseEmptyArg = [&](const Value *startV) -> bool {
    SmallVector<const Value *, 16> work;
    SmallPtrSet<const Value *, 32> seen;
    work.push_back(startV);
    while (!work.empty()) {
      const Value *cur = work.pop_back_val();
      if (!cur || !seen.insert(cur).second)
        continue;
      if (const auto *Arg = dyn_cast<Argument>(cur)) {
        if (Arg->getParent() == &F && state.emptyArgs.count(Arg))
          return true;
        continue;
      }
      if (const auto *BC = dyn_cast<BitCastOperator>(cur)) {
        work.push_back(BC->getOperand(0));
      } else if (const auto *ASC = dyn_cast<AddrSpaceCastOperator>(cur)) {
        work.push_back(ASC->getOperand(0));
      } else if (const auto *GEP = dyn_cast<GEPOperator>(cur)) {
        work.push_back(GEP->getPointerOperand());
      } else if (const auto *PN = dyn_cast<PHINode>(cur)) {
        for (const Value *inc : PN->incoming_values())
          work.push_back(inc);
      } else if (const auto *Sel = dyn_cast<SelectInst>(cur)) {
        work.push_back(Sel->getTrueValue());
        work.push_back(Sel->getFalseValue());
      } else if (const auto *FI = dyn_cast<FreezeInst>(cur)) {
        work.push_back(FI->getOperand(0));
      } else if (const auto *I2P = dyn_cast<IntToPtrInst>(cur)) {
        if (const auto *P2I = dyn_cast<PtrToIntOperator>(I2P->getOperand(0)))
          work.push_back(P2I->getPointerOperand());
      }
    }
    return false;
  };

  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      const auto *SI = dyn_cast<StoreInst>(&I);
      if (!SI || !SI->getValueOperand()->getType()->isPointerTy())
        continue;
      if (!exprMayUseEmptyArg(SI->getValueOperand()))
        continue;
      Andersen::PointsToInfo dstInfo;
      if (anders.getPointsToInfo(SI->getPointerOperand(), dstInfo)) {
        for (const Value *tgt : dstInfo.targets) {
          if (tgt)
            state.pollutedStoreTargets.insert(tgt->stripPointerCasts());
        }
      }
    }
  }
  return state;
}

bool HeapRegionOracle::sparrowValueDependsOnEmptyArg(const Function &F,
                                                     const Value *V) const {
  if (!V)
    return false;
  const AndersenAAResult *andersenAA =
      (aa_ && aa_->isInitialized()) ? aa_->getAndersenAA() : nullptr;
  if (!andersenAA)
    return false;

  const SparrowEmptyArgState &state = getSparrowEmptyArgState(F);
  if (!state.hasEmptyArg)
    return false;

  const Andersen &anders = andersenAA->getAndersen();
  SmallVector<const Value *, 16> work;
  SmallPtrSet<const Value *, 32> seen;
  work.push_back(V);
  while (!work.empty()) {
    const Value *cur = work.pop_back_val();
    if (!cur || !seen.insert(cur).second)
      continue;
    if (const auto *Arg = dyn_cast<Argument>(cur)) {
      if (Arg->getParent() == &F && state.emptyArgs.count(Arg))
        return true;
      continue;
    }
    if (const auto *BC = dyn_cast<BitCastOperator>(cur)) {
      work.push_back(BC->getOperand(0));
    } else if (const auto *ASC = dyn_cast<AddrSpaceCastOperator>(cur)) {
      work.push_back(ASC->getOperand(0));
    } else if (const auto *GEP = dyn_cast<GEPOperator>(cur)) {
      work.push_back(GEP->getPointerOperand());
    } else if (const auto *PN = dyn_cast<PHINode>(cur)) {
      for (const Value *inc : PN->incoming_values())
        work.push_back(inc);
    } else if (const auto *Sel = dyn_cast<SelectInst>(cur)) {
      work.push_back(Sel->getTrueValue());
      work.push_back(Sel->getFalseValue());
    } else if (const auto *FI = dyn_cast<FreezeInst>(cur)) {
      work.push_back(FI->getOperand(0));
    } else if (const auto *I2P = dyn_cast<IntToPtrInst>(cur)) {
      if (const auto *P2I = dyn_cast<PtrToIntOperator>(I2P->getOperand(0)))
        work.push_back(P2I->getPointerOperand());
    } else if (const auto *LI = dyn_cast<LoadInst>(cur)) {
      if (!state.pollutedStoreTargets.empty()) {
        Andersen::PointsToInfo liInfo;
        if (anders.getPointsToInfo(LI->getPointerOperand(), liInfo)) {
          for (const Value *tgt : liInfo.targets) {
            if (tgt && state.pollutedStoreTargets.count(tgt->stripPointerCasts()))
              return true;
          }
        }
      }
    } else if (const auto *CB = dyn_cast<CallBase>(cur)) {
      if (CB->getFunction() == &F) {
        for (const Use &arg : CB->args()) {
          if (arg.get() && arg.get()->getType()->isPointerTy())
            work.push_back(arg.get());
        }
      }
    }
  }
  return false;
}

const HeapRegionOracle::SparrowModSummary &
HeapRegionOracle::getOrComputeSparrowModSummary(const Function *callee) const {
  {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    auto it = sparrowModSummaries_.find(callee);
    if (it != sparrowModSummaries_.end() && it->second.computed)
      return it->second;
  }

  SparrowModSummary res;
  res.computed = true;
  res.safe = false;

  const AndersenAAResult *andersenAA =
      (aa_ && aa_->isInitialized()) ? aa_->getAndersenAA() : nullptr;
  if (!callee || callee->isDeclaration() || callee->empty() || !andersenAA) {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    return (sparrowModSummaries_[callee] = std::move(res));
  }

  const Andersen &anders = andersenAA->getAndersen();
  const seadsa::AllocWrapInfo *awi =
      aa_ ? aa_->getSeaDsaAllocWrapInfo() : nullptr;

  SmallPtrSet<const Function *, 16> seenFns;
  SmallVector<const Function *, 16> fnWork;
  seenFns.insert(callee);
  fnWork.push_back(callee);

  std::unordered_set<const Value *> modSet;
  struct PendingFree {
    const Function *inFn = nullptr;
    const Value *ptr = nullptr;
  };
  SmallVector<PendingFree, 8> pendingFrees;
  bool safe = true;
  unsigned visitedCount = 0;

  auto addPtrTargets = [&](const Function &inFn, const Value *p) -> bool {
    if (!p || !p->getType()->isPointerTy())
      return false;
    const Value *st = p->stripPointerCasts();
    if (!st)
      return false;
    if (isa<ConstantPointerNull>(st))
      return true;
    const RootedPointer rp = peelPointerRoot(st, dl_);
    if (const auto *directAI = dyn_cast_or_null<AllocaInst>(rp.base)) {
      if (directAI->getFunction() == &inFn &&
          hasOnlyDirectLoadStoreUses(directAI)) {
        return true;
      }
    }
    if (sparrowValueDependsOnEmptyArg(inFn, st))
      return false;
    Andersen::PointsToInfo ptsInfo;
    if (!anders.getPointsToInfo(st, ptsInfo) || !ptsInfo.tracked ||
        ptsInfo.containsUniversal || ptsInfo.containsUnidentified ||
        (!anders.isContextSensitive() && ptsInfo.hasEmptyPts)) {
      return false;
    }
    if (ptsInfo.targets.empty())
      return ptsInfo.containsNull;

    const SparrowEmptyArgState &emptyState = getSparrowEmptyArgState(inFn);
    if (emptyState.hasEmptyArg) {
      for (const Value *tgt : ptsInfo.targets) {
        if (tgt &&
            emptyState.pollutedStoreTargets.count(tgt->stripPointerCasts()))
          return false;
      }
    }

    for (const Value *tgt : ptsInfo.targets) {
      const Value *base = tgt ? tgt->stripPointerCasts() : nullptr;
      if (!base)
        return false;
      if (isa<AllocaInst>(base) || isa<CallBase>(base)) {
        modSet.insert(base);
      } else if (const auto *GV = dyn_cast<GlobalVariable>(base)) {
        if ((GV->isDeclaration() &&
             !isKnownPosixExternalGlobal(GV->getName())) ||
            GV->isInterposable() || GV->hasExternalWeakLinkage()) {
          return false;
        }
        modSet.insert(GV);
      } else {
        return false;
      }
    }
    return true;
  };

  while (!fnWork.empty() && safe) {
    const Function *fn = fnWork.pop_back_val();
    if (!fn || fn->isDeclaration() || fn->empty())
      continue;
    if (++visitedCount > 256) {
      safe = false;
      break;
    }

    const TargetLibraryInfo *fnTli =
        (aa_ && aa_->getTargetLibraryInfo())
            ? &const_cast<llvm::TargetLibraryInfoWrapperPass *>(
                   aa_->getTargetLibraryInfo())
                   ->getTLI(*fn)
            : nullptr;

    for (const BasicBlock &BB : *fn) {
      if (!safe)
        break;
      for (const Instruction &I : BB) {
        if (const auto *SI = dyn_cast<StoreInst>(&I)) {
          if (!addPtrTargets(*fn, SI->getPointerOperand())) {
            safe = false;
            break;
          }
        } else if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
          if (!addPtrTargets(*fn, RMW->getPointerOperand())) {
            safe = false;
            break;
          }
        } else if (const auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
          if (!addPtrTargets(*fn, CX->getPointerOperand())) {
            safe = false;
            break;
          }
        } else if (const auto *MI = dyn_cast<MemIntrinsic>(&I)) {
          if (!addPtrTargets(*fn, MI->getRawDest())) {
            safe = false;
            break;
          }
        } else if (const auto *subCB = dyn_cast<CallBase>(&I)) {
          if (isLifetimeOrDbgIntrinsic(subCB) ||
              subCB->doesNotAccessMemory() || subCB->onlyReadsMemory()) {
            continue;
          }
          if (subCB->isInlineAsm()) {
            safe = false;
            break;
          }
          const ResolvedCallTargets subRct = resolveCallTargets(*subCB);
          if (!subRct.isClosed) {
            safe = false;
            break;
          }
          for (const Function *tgt : subRct.targets) {
            if (!tgt) {
              safe = false;
              break;
            }
            if (!tgt->isDeclaration()) {
              if (seenFns.insert(tgt).second)
                fnWork.push_back(tgt);
              continue;
            }
            if (subCB->getType()->isPointerTy() &&
                ((fnTli && llvm::isAllocationFn(subCB, fnTli) &&
                  !calleeIsReallocator(tgt, specs_)) ||
                 (functionMayAllocateExternally(tgt, awi, specs_) &&
                  !calleeIsReallocator(tgt, specs_)))) {
              continue;
            }
            if (isVerificationNoEffectHelper(tgt->getName()))
              continue;
            if (specs_ &&
                (specs_->isNoEffect(tgt) || specs_->isExitFunction(tgt) ||
                 specs_->getCategories(tgt).count(
                     lotus::alias::FunctionCategory::MemoryCompare) ||
                 specs_->getCategories(tgt).count(
                     lotus::alias::FunctionCategory::MathFunction))) {
              continue;
            }
            if ((fnTli && llvm::isFreeCall(subCB, fnTli)) ||
                (specs_ && specs_->isDeallocator(tgt))) {
              if (subCB->arg_size() >= 1)
                pendingFrees.push_back({fn, subCB->getArgOperand(0)});
              else
                safe = false;
              continue;
            }
            if (specs_) {
              auto mr = specs_->getModRefInfo(tgt);
              if (!mr.modifiedArgs.empty() && !mr.modifiesReturn) {
                bool allOk = true;
                for (int idx : mr.modifiedArgs) {
                  if (idx < 0 || static_cast<unsigned>(idx) >= subCB->arg_size()) {
                    allOk = false;
                    break;
                  }
                  const Value *argPtr =
                      subCB->getArgOperand(static_cast<unsigned>(idx));
                  if (!argPtr->getType()->isPointerTy())
                    continue;
                  if (!addPtrTargets(*fn, argPtr)) {
                    allOk = false;
                    break;
                  }
                }
                if (allOk)
                  continue;
              }
            }
            safe = false;
            break;
          }
          if (!safe)
            break;
        }
      }
    }
  }

  if (safe && !pendingFrees.empty()) {
    for (const PendingFree &pf : pendingFrees) {
      if (!pf.ptr || !pf.ptr->getType()->isPointerTy() ||
          sparrowValueDependsOnEmptyArg(*pf.inFn, pf.ptr)) {
        safe = false;
        break;
      }
      const Value *st = pf.ptr->stripPointerCasts();
      if (st && isa<ConstantPointerNull>(st))
        continue;
      Andersen::PointsToInfo freeInfo;
      if (!anders.getPointsToInfo(st, freeInfo) || !freeInfo.tracked ||
          freeInfo.containsUniversal || freeInfo.containsUnidentified ||
          (!anders.isContextSensitive() && freeInfo.hasEmptyPts)) {
        safe = false;
        break;
      }
      for (const Value *tgt : freeInfo.targets) {
        const Value *base = tgt ? tgt->stripPointerCasts() : nullptr;
        const auto *allocI = dyn_cast_or_null<Instruction>(base);
        if (!allocI || !seenFns.count(allocI->getFunction()) ||
            allocI->getFunction()->getReturnType()->isPointerTy()) {
          safe = false;
          break;
        }
      }
      if (!safe)
        break;
    }
  }

  res.safe = safe;
  if (safe)
    res.modifiedObjects.assign(modSet.begin(), modSet.end());

  std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
  return (sparrowModSummaries_[callee] = std::move(res));
}

uint32_t HeapRegionOracle::getOrCreateValueRegion(const Value *val,
                                                  const Function *owningFn,
                                                  bool stackConfined) const {
  auto it = valRegionIds_.find(val);
  if (it != valRegionIds_.end())
    return it->second;
  const uint32_t id = nextRegionId_++;
  valRegionIds_[val] = id;
  RegionMeta meta;
  meta.regionId = id;
  meta.canonicalAlloc = val;
  meta.owningFunction = owningFn;
  meta.isGlobal = isa<GlobalVariable>(val);
  meta.isHeap = isa<CallBase>(val);
  meta.isStackConfined = stackConfined;
  meta.isStrictlyLocal =
      stackConfined && isa<AllocaInst>(val) && hasOnlyDirectLoadStoreUses(val);
  regionMeta_[id] = meta;
  return id;
}

uint32_t HeapRegionOracle::getOrCreateNodeRegion(const seadsa::Node *node,
                                                 const Function *owningFn,
                                                 const Value *canonicalAlloc,
                                                 bool stackConfined) const {
  auto it = nodeRegionIds_.find(node);
  if (it != nodeRegionIds_.end())
    return it->second;
  const uint32_t id = nextRegionId_++;
  nodeRegionIds_[node] = id;
  RegionMeta meta;
  meta.regionId = id;
  meta.canonicalAlloc = canonicalAlloc;
  meta.owningFunction = owningFn;
  meta.isGlobal = node && (node->getNodeType().global ||
                           node->getNodeType().externGlobal);
  meta.isHeap = node && node->isHeap();
  meta.isStackConfined = stackConfined;
  meta.isStrictlyLocal = stackConfined && canonicalAlloc &&
                         isa<AllocaInst>(canonicalAlloc) &&
                         hasOnlyDirectLoadStoreUses(canonicalAlloc);
  regionMeta_[id] = meta;
  return id;
}

std::optional<uint32_t>
HeapRegionOracle::getSeaDsaRegionId(const Function &fn,
                                    const seadsa::Node &node) const {
  std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
  const auto &sites = node.getAllocSites();
  const Value *site = sites.size() == 1 ? *sites.begin() : nullptr;
  const auto *gv = dyn_cast_or_null<GlobalVariable>(site);
  if (node.isUnknown() || node.isIntToPtr() || node.isPtrToInt() ||
      ((node.isExternal() || node.isIncomplete()) &&
       !(gv && isKnownPosixExternalGlobal(gv->getName()))))
    return std::nullopt;
  if (gv)
    return getOrCreateValueRegion(gv, nullptr, false);
  if (const auto *ai = dyn_cast_or_null<AllocaInst>(site)) {
    const auto nt = node.getNodeType();
    const bool confined = ai->getFunction() == &fn && !nt.global && !nt.externGlobal;
    return getOrCreateValueRegion(ai, ai->getFunction(), confined);
  }
  return getOrCreateNodeRegion(&node, &fn, site, false);
}

std::optional<int64_t>
HeapRegionOracle::getSeaDsaObjectOrigin(const Function &fn,
                                       const seadsa::Node &node) const {
  std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
  if (!seadsa_ || !seadsa_->hasGraph(fn) || node.isArray() ||
      node.isOffsetCollapsed() || node.getAllocSites().size() != 1)
    return std::nullopt;
  // Insert a conservative sentinel before following actuals. A recursive
  // origin without an independently known base must not prove a displacement.
  const auto [it, inserted] = siteOrigins_.try_emplace(&node, std::nullopt);
  if (!inserted)
    return it->second;
  auto &graph = const_cast<seadsa::GlobalAnalysis *>(seadsa_)->getGraph(fn);
  const Value *site = *node.getAllocSites().begin();
  auto result = getUniqueSiteOffsetInGraph(graph, site, &node);
  if (result)
    return it->second = result;

  // The inverse case: the caller only sees the returned pointer. Align the
  // allocation in the callee graph with the returned cell, not with offset
  // zero. A factory may legitimately return a pointer into an object.
  if (const auto *allocation = dyn_cast<CallBase>(site)) {
    const Function *factory = allocation->getFunction();
    if (factory != &fn && !isFunctionRecursive(factory) &&
        seadsa_->hasGraph(*factory)) {
      const auto &source = seadsa_->getGraph(*factory);
      const auto *base = source.findCell(*allocation);
      if (base && !base->isNull() && source.hasRetCell(*factory)) {
        const auto &ret = source.getRetCell(*factory);
        const auto *object = base->getNode();
        if (ret.getNode() == object && !object->isArray() &&
            !object->isOffsetCollapsed() && object->getAllocSites().size() == 1) {
          for (const User *user : factory->users()) {
            auto *call = dyn_cast<CallBase>(user);
            if (!call || call->getFunction() != &fn ||
                call->getCalledFunction() != factory)
              continue;
            const auto *value = graph.findCell(*call);
            if (!value || value->getNode() != &node)
              continue;
            const int64_t candidate = int64_t(value->getOffset()) +
                                      base->getOffset() - ret.getOffset();
            if (result && *result != candidate)
              return std::nullopt;
            result = candidate;
          }
          if (result)
            return it->second = result;
        }
      }
    }
  }

  // CS callee graphs often omit the caller's SSA allocation. If every use
  // is a direct call, align the callee and caller coordinates at the formal.
  // An allocation site alone cannot tell us which subobject a call passes.
  if (!fn.hasLocalLinkage() || fn.use_empty() || isFunctionRecursive(&fn) ||
      seadsa_->kind() == seadsa::GlobalAnalysisKind::CONTEXT_INSENSITIVE)
    return std::nullopt;
  for (const Argument &arg : fn.args()) {
    if (!arg.getType()->isPointerTy() || !graph.hasCell(arg))
      continue;
    const auto &formal = graph.getCell(arg);
    if (formal.getNode() != &node)
      continue;
    if (arg.hasByValAttr())
      return std::nullopt;
    for (const Use &use : fn.uses()) {
      const auto *cb = dyn_cast<CallBase>(use.getUser());
      if (!cb || !cb->isCallee(&use) || cb->getCalledFunction() != &fn ||
          arg.getArgNo() >= cb->arg_size() || !seadsa_->hasGraph(*cb->getFunction()))
        return std::nullopt;
      auto &caller = const_cast<seadsa::GlobalAnalysis *>(seadsa_)
                         ->getGraph(*cb->getFunction());
      const Value *ptr = cb->getArgOperand(arg.getArgNo())->stripPointerCasts();
      const auto *actual = caller.findCell(*ptr);
      if (!actual)
        return std::nullopt;
      const auto *target = actual->getNode();
      if (!target || target->getAllocSites().size() != 1 ||
          *target->getAllocSites().begin() != site)
        return std::nullopt;
      auto base = getSeaDsaObjectOrigin(*cb->getFunction(), *target);
      if (!base)
        return std::nullopt;
      const __int128 origin = static_cast<__int128>(*base) +
                              formal.getOffset() - actual->getOffset();
      if (origin < INT64_MIN || origin > INT64_MAX ||
          (result && *result != origin))
        return std::nullopt;
      result = static_cast<int64_t>(origin);
    }
  }
  siteOrigins_[&node] = result;
  return result;
}

const RegionMeta *HeapRegionOracle::getRegionMeta(uint32_t regionId) const {
  auto it = regionMeta_.find(regionId);
  return (it != regionMeta_.end()) ? &it->second : nullptr;
}

uint32_t
HeapRegionOracle::getOrCreateRecentRegion(uint32_t summaryRegionId) const {
  if (summaryRegionId == 0)
    return 0;
  const RegionMeta *meta = getRegionMeta(summaryRegionId);
  if (!meta)
    return 0;
  if (meta->isRecentInstance)
    return summaryRegionId;
  if (meta->isGlobal)
    return summaryRegionId;
  auto sit = summaryToRecent_.find(summaryRegionId);
  if (sit != summaryToRecent_.end())
    return sit->second;
  const uint32_t recentId = nextRegionId_++;
  RegionMeta rmeta = *meta;
  rmeta.regionId = recentId;
  rmeta.isRecentInstance = true;
  rmeta.pairedSummaryRegionId = summaryRegionId;
  regionMeta_[recentId] = rmeta;
  summaryToRecent_[summaryRegionId] = recentId;
  return recentId;
}

std::optional<uint32_t>
HeapRegionOracle::findRecentRegion(uint32_t summaryRegionId) const {
  auto it = summaryToRecent_.find(summaryRegionId);
  if (it != summaryToRecent_.end())
    return it->second;
  return std::nullopt;
}

bool HeapRegionOracle::isSingleLiveObjectRegion(uint32_t regionId) const {
  const RegionMeta *m = getRegionMeta(regionId);
  if (!m)
    return false;
  if (m->isRecentInstance)
    return true;
  if (m->isGlobal) {
    if (const auto *GV = dyn_cast_or_null<GlobalVariable>(m->canonicalAlloc)) {
      return (!GV->isDeclaration() ||
              isKnownPosixExternalGlobal(GV->getName())) &&
             !GV->isInterposable() && !GV->hasExternalWeakLinkage();
    }
    return false;
  }
  if (m->owningFunction && isFunctionRecursive(m->owningFunction))
    return false;
  if (const auto *AI = dyn_cast_or_null<AllocaInst>(m->canonicalAlloc)) {
    return AI->isStaticAlloca() || !isBlockInLoop(AI->getParent());
  }
  if (const auto *CB = dyn_cast_or_null<CallBase>(m->canonicalAlloc)) {
    return !isBlockInLoop(CB->getParent());
  }
  return false;
}

std::optional<uint32_t> HeapRegionOracle::getCanonicalAllocationRegionId(
    const Function &F, const Instruction &allocInst) const {
  if (!allocInst.getType() || !allocInst.getType()->isPointerTy())
    return std::nullopt;
  ResolvedAccess ra = resolveAccess(F, &allocInst, &allocInst, 0, nullptr);
  if (ra.kind == AccessResolutionKind::ExactTargets && ra.targets.size() == 1 &&
      ra.targets.front().isValid()) {
    const uint32_t rid = ra.targets.front().regionId;
    if (const RegionMeta *m = getRegionMeta(rid))
      return m->isRecentInstance ? m->pairedSummaryRegionId : rid;
    return rid;
  }
  return std::nullopt;
}

std::optional<uint32_t>
HeapRegionOracle::getGlobalRegionId(const GlobalVariable *GV) const {
  if (!GV || (GV->isDeclaration() && !isKnownPosixExternalGlobal(GV->getName())))
    return std::nullopt;
  return getOrCreateValueRegion(GV, nullptr, false);
}

std::optional<uint64_t>
HeapRegionOracle::getConstantObjectSizeBytes(uint32_t regionId) const {
  auto it = regionMeta_.find(regionId);
  if (it == regionMeta_.end())
    return std::nullopt;
  if (it->second.constantSizeBytes.has_value())
    return it->second.constantSizeBytes;
  const Value *alloc = it->second.canonicalAlloc;
  if (!alloc)
    return std::nullopt;
  const Function *fn = it->second.owningFunction;
  const TargetLibraryInfo *tli =
      (aa_ && aa_->getTargetLibraryInfo() && fn)
          ? &const_cast<llvm::TargetLibraryInfoWrapperPass *>(
                 aa_->getTargetLibraryInfo())
                 ->getTLI(*fn)
          : nullptr;
  const seadsa::AllocWrapInfo *awi =
      aa_ ? aa_->getSeaDsaAllocWrapInfo() : nullptr;
  auto sz = getConstantAllocationSize(alloc, dl_, tli, specs_, awi);
  if (sz.has_value())
    it->second.constantSizeBytes = sz;
  return sz;
}

DynamicAllocSizeArgs
HeapRegionOracle::getDynamicAllocSizeArgs(const CallBase &CB) const {
  DynamicAllocSizeArgs args;
  const Value *op = CB.getCalledOperand()
                        ? CB.getCalledOperand()->stripPointerCasts()
                        : nullptr;
  const auto *callee = dyn_cast_or_null<Function>(op);
  if (!callee)
    return args;
  const StringRef name = callee->getName();
  if ((name == "calloc" || name == "xcalloc") && CB.arg_size() >= 2) {
    args.countArgIdx = 0;
    args.sizeArgIdx = 1;
    return args;
  }
  if (name == "reallocarray" && CB.arg_size() >= 3) {
    args.countArgIdx = 1;
    args.sizeArgIdx = 2;
    return args;
  }
  if (name == "malloc" || name == "xmalloc" || name == "xzalloc" ||
      name == "valloc" || name == "pvalloc") {
    if (CB.arg_size() >= 1)
      args.sizeArgIdx = 0;
    return args;
  }
  if ((name == "aligned_alloc" || name == "memalign" || name == "realloc" ||
       name == "xrealloc" || name == "reallocf") &&
      CB.arg_size() >= 2) {
    args.sizeArgIdx = 1;
    return args;
  }
  if (specs_ && specs_->isAllocator(callee)) {
    if (auto info = specs_->getAllocatorInfo(callee)) {
      if (info->returnsPointer && info->sizeArgIndex >= 0 &&
          static_cast<unsigned>(info->sizeArgIndex) < CB.arg_size()) {
        args.sizeArgIdx = info->sizeArgIndex;
      }
    }
  }
  return args;
}

bool HeapRegionOracle::isStackConfinedTo(uint32_t regionId,
                                         const Function &F) const {
  const RegionMeta *m = getRegionMeta(regionId);
  return m && m->isStackConfined && m->owningFunction == &F;
}

bool HeapRegionOracle::isStrictlyLocalTo(uint32_t regionId,
                                         const Function &F) const {
  const RegionMeta *m = getRegionMeta(regionId);
  return m && m->isStrictlyLocal && m->owningFunction == &F;
}

bool HeapRegionOracle::isLocalAllocaOf(uint32_t regionId,
                                       const Function &F) const {
  const RegionMeta *m = getRegionMeta(regionId);
  return m && m->canonicalAlloc && isa<AllocaInst>(m->canonicalAlloc) &&
         m->owningFunction == &F;
}

const std::vector<const Value *> &
HeapRegionOracle::getFallbackCandidateObjects(const Function &F) const {
  auto it = fallbackFuncRegions_.find(&F);
  if (it != fallbackFuncRegions_.end())
    return it->second;
  auto &vec = fallbackFuncRegions_[&F];
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      if (isa<AllocaInst>(&I))
        vec.push_back(&I);
    }
  }
  for (const GlobalVariable &G : module_.globals()) {
    if (!G.isDeclaration() || isKnownPosixExternalGlobal(G.getName()))
      vec.push_back(&G);
  }
  return vec;
}

ResolvedAccess HeapRegionOracle::resolveAccess(const Function &F,
                                               const Instruction *ctxInst,
                                               const Value *ptr,
                                               uint64_t accessBytes,
                                               const Type *accessType) const {
  if (!ptr || !ptr->getType()->isPointerTy())
    return {};
  const AccessCacheKey key{&F, ptr, accessBytes};
  {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    auto it = resolveAccessCache_.find(key);
    if (it != resolveAccessCache_.end())
      return it->second;
  }
  ResolvedAccess out =
      resolveAccessUncached(F, ctxInst, ptr, accessBytes, accessType);
  {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    resolveAccessCache_.emplace(key, out);
  }
  return out;
}

ResolvedAccess HeapRegionOracle::resolveAccessUncached(const Function &F,
                                                       const Instruction *,
                                                       const Value *ptr,
                                                       uint64_t accessBytes,
                                                       const Type *) const {
  ResolvedAccess out;
  // Access width is independent of offset precision. Preserve it even for
  // collapsed/unknown-offset targets so typed memory summaries cannot be
  // confused with other access widths. A negative offset still denotes a
  // whole-object overlap and prevents strong updates.
  if (!ptr || !ptr->getType()->isPointerTy())
    return out;

  const Value *stripped = ptr->stripPointerCasts();
  if (!stripped)
    return out;
  if (isa<ConstantPointerNull>(stripped)) {
    out.kind = AccessResolutionKind::NullOnly;
    return out;
  }
  if (isa<UndefValue>(stripped))
    return out;

  if (const auto *slot = dyn_cast<AllocaInst>(stripped)) {
    if (slot->getFunction() == &F && !isFunctionRecursive(&F) &&
        isIsolatedCopySlot(*slot)) {
      const auto id = getOrCreateValueRegion(slot, &F, true);
      out.kind = AccessResolutionKind::ExactTargets;
      out.targets.push_back({id, 0, accessBytes, accessBytes == 0});
      return out;
    }
  }

  if (seadsa_ && seadsa_->hasGraph(F)) {
    seadsa::Graph &G = const_cast<seadsa::GlobalAnalysis *>(seadsa_)->getGraph(F);
    int64_t extraOffset = 0;
    bool validExtraOffset = true;
    const Value *cellBaseVal = stripped;
    const auto *found = G.findCell(*stripped);
    if (!found) {
      const RootedPointer rp = peelPointerRoot(stripped, dl_);
      if (rp.base) {
        found = G.findCell(*rp.base);
        extraOffset = rp.offset;
        validExtraOffset = rp.hasConstOffset;
        cellBaseVal = rp.base;
      }
    }
    if (found && !found->isNull()) {
      const auto &cell = *found;
      const seadsa::Node *n = cell.getNode();
      const auto &allocSites = n->getAllocSites();
      const Value *uniqueSite =
          (allocSites.size() == 1) ? *allocSites.begin() : nullptr;
      const auto *posixExtGV = dyn_cast_or_null<GlobalVariable>(uniqueSite);
      const bool allowPosixExtGlobal =
          posixExtGV && isKnownPosixExternalGlobal(posixExtGV->getName()) &&
          !n->isUnknown() && !n->isIntToPtr() && !n->isPtrToInt();
      if (!allowPosixExtGlobal &&
          (n->isUnknown() || n->isIntToPtr() || n->isPtrToInt() ||
           n->isExternal() || n->isIncomplete())) {
        return out; // Unknown -> conservative
      }

      // For Sea-DSA array nodes (`n->isArray()`), `cell.getOffset()` is folded
      // modulo the element stride rather than being a whole-object byte offset.
      // Never treat a folded array-element offset as byte offset 0 of the whole
      // object (which would misread arr[i] as arr[0] on constant globals).
      const int64_t rawOff = static_cast<int64_t>(cell.getOffset());
      const int64_t effOff =
          (!n->isOffsetCollapsed() && !n->isArray() && validExtraOffset &&
           rawOff + extraOffset >= 0 &&
           (extraOffset == 0 ||
            static_cast<uint64_t>(rawOff + extraOffset) < n->size()))
              ? (rawOff + extraOffset)
              : -1;

      const TargetLibraryInfo *tli =
          (aa_ && aa_->getTargetLibraryInfo())
              ? &const_cast<llvm::TargetLibraryInfoWrapperPass *>(
                     aa_->getTargetLibraryInfo())
                     ->getTLI(F)
              : nullptr;
      const seadsa::AllocWrapInfo *awi =
          aa_ ? aa_->getSeaDsaAllocWrapInfo() : nullptr;
      const bool isSeaDsaCS =
          aa_ && aa_->getConfig().impl == lotus::AAConfig::Implementation::SeaDsa &&
          aa_->getConfig().ctxSens != lotus::AAConfig::ContextSensitivity::None;

      if (!uniqueSite && !allocSites.empty()) {
        if (const auto *callerCB = dyn_cast_or_null<CallBase>(
                peelPointerRoot(cellBaseVal, dl_).base)) {
          if (callerCB->getFunction() == &F) {
            const Value *op = callerCB->getCalledOperand()
                                  ? callerCB->getCalledOperand()
                                        ->stripPointerCasts()
                                  : nullptr;
            const auto *wrapFn = dyn_cast_or_null<Function>(op);
            if (wrapFn && !wrapFn->isDeclaration() &&
                !isFunctionRecursive(wrapFn)) {
              DefinedAllocWrapperInfo wi =
                  inspectDefinedAllocWrapper(wrapFn, dl_, tli, specs_, awi);
              if (wi.valid) {
                bool allInChain = true;
                for (const Value *site : allocSites) {
                  if (site == callerCB)
                    continue;
                  const auto *siteCB = dyn_cast_or_null<CallBase>(site);
                  if (!siteCB ||
                      std::find(wi.wrapperFns.begin(), wi.wrapperFns.end(),
                                siteCB->getFunction()) == wi.wrapperFns.end()) {
                    allInChain = false;
                    break;
                  }
                }
                if (allInChain && !isSeaDsaCS) {
                  for (const Function *wf : wi.wrapperFns) {
                    if (!wf->hasOneUse()) {
                      allInChain = false;
                      break;
                    }
                  }
                }
                if (allInChain)
                  uniqueSite = callerCB;
              }
            }
          }
        }
      }

      const bool ntGlobal =
          n->getNodeType().global || n->getNodeType().externGlobal;
      // A wrapper may name a unique caller allocation even when its node
      // contains the complete allocator chain.
      const auto id = uniqueSite && allocSites.size() != 1
                          ? std::optional<uint32_t>(getOrCreateNodeRegion(
                                n, &F, uniqueSite, false))
                          : getSeaDsaRegionId(F, *n);
      if (!id)
        return out;
      const uint32_t regionId = *id;

      int64_t objOff = effOff;
      bool validSiteOffset = true;
      if (uniqueSite) {
        if (n->isArray()) {
          // Recover exact constant byte offset only when the pointer peels
          // directly to uniqueSite with a purely constant GEP offset.
          const RootedPointer directRp = peelPointerRoot(stripped, dl_);
          if (directRp.base == uniqueSite && directRp.hasConstOffset &&
              directRp.offset >= 0) {
            objOff = directRp.offset;
          } else {
            validSiteOffset = false;
            objOff = -1;
          }
        } else {
          auto siteOff = allocSites.size() == 1
                             ? getSeaDsaObjectOrigin(F, *n)
                             : getUniqueSiteOffsetInGraph(G, uniqueSite, n);
          if (!siteOff || effOff < 0 || effOff < *siteOff ||
              static_cast<__int128>(effOff) - *siteOff > INT64_MAX) {
            validSiteOffset = false;
            objOff = -1;
          } else {
            objOff = effOff - *siteOff;
          }
        }
      }

      const bool disjointCell =
          (validSiteOffset && effOff >= 0 && objOff >= 0 && accessBytes > 0 &&
           !n->isOffsetCollapsed() &&
           !hasOverlappingAccessedTypes(n, static_cast<unsigned>(effOff),
                                        accessBytes, dl_));

      bool singletonObject = false;
      if (!n->isArray() && uniqueSite) {
        if (const auto *GV = dyn_cast<GlobalVariable>(uniqueSite)) {
          singletonObject =
              (!GV->isDeclaration() || isKnownPosixExternalGlobal(GV->getName())) &&
              !GV->isInterposable() && !GV->hasExternalWeakLinkage();
        } else if (const auto *AI = dyn_cast<AllocaInst>(uniqueSite)) {
          singletonObject = !isFunctionRecursive(AI->getFunction()) &&
                            AI->isStaticAlloca();
        } else if (const auto *CB = dyn_cast<CallBase>(uniqueSite)) {
          if (CB->getFunction() == &F) {
            singletonObject = !isBlockInLoop(CB->getParent()) && !ntGlobal &&
                              !isFunctionRecursive(&F);
          } else if (const auto *callerCB = dyn_cast_or_null<CallBase>(
                         peelPointerRoot(cellBaseVal, dl_).base)) {
            if (callerCB->getFunction() == &F &&
                !isBlockInLoop(callerCB->getParent()) && !ntGlobal &&
                !isFunctionRecursive(&F)) {
              const Value *op = callerCB->getCalledOperand()
                                    ? callerCB->getCalledOperand()
                                          ->stripPointerCasts()
                                    : nullptr;
              const auto *wrapFn = dyn_cast_or_null<Function>(op);
              if (wrapFn && wrapFn == CB->getFunction() &&
                  !isFunctionRecursive(wrapFn) &&
                  (wrapFn->hasOneUse() ||
                   (aa_ && aa_->getConfig().impl ==
                                lotus::AAConfig::Implementation::SeaDsa &&
                    aa_->getConfig().ctxSens !=
                        lotus::AAConfig::ContextSensitivity::None))) {
                singletonObject = true;
              }
            }
          }
        }
      }

      RegionKey rk;
      rk.regionId = regionId;
      if (disjointCell) {
        rk.offset = objOff;
        rk.size = accessBytes;
      } else {
        rk.offset = -1;
        rk.size = accessBytes;
      }
      rk.isSummary = !singletonObject;
      out.kind = AccessResolutionKind::ExactTargets;
      out.targets.push_back(rk);
      return out;
    }
  }

  // Fallback path (SparrowAA, DyckAA, TPA, Combined, or AA=nullptr):
  const RootedPointer rp = peelPointerRoot(stripped, dl_);
  if (rp.base) {
    if (const auto *AI = dyn_cast<AllocaInst>(rp.base)) {
      if (AI->getFunction() == &F) {
        const bool confined = hasOnlyDirectLoadStoreUses(AI);
        if (confined || (aa_ && aa_->isInitialized())) {
          const bool knownDirectOnly = confined;
          if (knownDirectOnly) {
            const uint32_t rid = getOrCreateValueRegion(AI, &F, true);
            const bool singleton = rp.hasConstOffset && rp.offset >= 0 &&
                                   accessBytes > 0 && AI->isStaticAlloca() &&
                                   !isFunctionRecursive(&F);
            RegionKey rk;
            rk.regionId = rid;
            rk.offset = (rp.hasConstOffset && rp.offset >= 0) ? rp.offset : -1;
            rk.size = accessBytes;
            rk.isSummary = !singleton;
            out.kind = AccessResolutionKind::ExactTargets;
            out.targets.push_back(rk);
            return out;
          }
        }
      }
    } else if (const auto *GV = dyn_cast<GlobalVariable>(rp.base)) {
      if ((!GV->isDeclaration() || isKnownPosixExternalGlobal(GV->getName())) &&
          !GV->isInterposable() && !GV->hasExternalWeakLinkage() &&
          hasOnlyDirectLoadStoreUses(GV)) {
        const uint32_t rid = getOrCreateValueRegion(GV, nullptr, false);
        RegionKey rk;
        rk.regionId = rid;
        rk.offset = (rp.hasConstOffset && rp.offset >= 0) ? rp.offset : -1;
        rk.size = accessBytes;
        rk.isSummary = (rk.offset < 0 || accessBytes == 0);
        out.kind = AccessResolutionKind::ExactTargets;
        out.targets.push_back(rk);
        return out;
      }
    } else if (const auto *CB = dyn_cast<CallBase>(rp.base)) {
      if (CB->getFunction() == &F && !isBlockInLoop(CB->getParent()) &&
          !isFunctionRecursive(&F) && hasOnlyDirectLoadStoreUses(CB)) {
        const Value *op = CB->getCalledOperand()
                              ? CB->getCalledOperand()->stripPointerCasts()
                              : nullptr;
        const auto *callee = dyn_cast_or_null<Function>(op);
        const TargetLibraryInfo *tli =
            (aa_ && aa_->getTargetLibraryInfo())
                ? &const_cast<llvm::TargetLibraryInfoWrapperPass *>(
                       aa_->getTargetLibraryInfo())
                       ->getTLI(F)
                : nullptr;
        const seadsa::AllocWrapInfo *awi =
            aa_ ? aa_->getSeaDsaAllocWrapInfo() : nullptr;
        bool isFreshAlloc =
            (tli && llvm::isAllocationFn(CB, tli) &&
             !calleeIsReallocator(callee, specs_)) ||
            (callee && callee->isDeclaration() &&
             functionMayAllocateExternally(callee, awi, specs_) &&
             !calleeIsReallocator(callee, specs_));
        if (!isFreshAlloc && callee && !callee->isDeclaration() &&
            !callee->empty() && !isFunctionRecursive(callee)) {
          isFreshAlloc =
              inspectDefinedAllocWrapper(callee, dl_, tli, specs_, awi).valid;
        }
        if (isFreshAlloc) {
          const uint32_t rid = getOrCreateValueRegion(CB, &F, false);
          RegionKey rk;
          rk.regionId = rid;
          rk.offset = (rp.hasConstOffset && rp.offset >= 0) ? rp.offset : -1;
          rk.size = accessBytes;
          rk.isSummary = false;
          out.kind = AccessResolutionKind::ExactTargets;
          out.targets.push_back(rk);
          return out;
        }
      }
    }
  }

  if (aa_ && aa_->isInitialized()) {
    if (const AndersenAAResult *andersenAA = aa_->getAndersenAA()) {
      const Andersen &anders = andersenAA->getAndersen();
      if (sparrowValueDependsOnEmptyArg(F, stripped))
        return out;
      Andersen::PointsToInfo ptsInfo;
      if (!andersenAA->getPointsToInfo(stripped, ptsInfo) ||
          !ptsInfo.tracked || ptsInfo.containsUniversal ||
          ptsInfo.containsUnidentified ||
          (!andersenAA->isContextSensitive() && ptsInfo.hasEmptyPts)) {
        return out;
      }
      if (ptsInfo.targets.empty()) {
        if (ptsInfo.containsNull)
          out.kind = AccessResolutionKind::NullOnly;
        return out;
      }

      const SparrowEmptyArgState &emptyState = getSparrowEmptyArgState(F);
      if (emptyState.hasEmptyArg) {
        for (const Value *tgt : ptsInfo.targets) {
          if (tgt &&
              emptyState.pollutedStoreTargets.count(tgt->stripPointerCasts()))
            return out;
        }
      }

      const Value *uniqueDirectBase = nullptr;
      if (ptsInfo.targets.size() == 1 && rp.base) {
        const Value *singleTgt = ptsInfo.targets.front()->stripPointerCasts();
        if (rp.base->stripPointerCasts() == singleTgt)
          uniqueDirectBase = singleTgt;
      }

      for (const Value *tgt : ptsInfo.targets) {
        const auto *base = tgt ? tgt->stripPointerCasts() : nullptr;
        uint32_t rid = 0;
        bool singleton = false;
        if (const auto *AI = dyn_cast_or_null<AllocaInst>(base)) {
          const bool stackConfined =
              AI->getFunction() == &F && hasOnlyDirectLoadStoreUses(AI);
          rid = getOrCreateValueRegion(AI, AI->getFunction(), stackConfined);
          singleton = (uniqueDirectBase == AI) && AI->getFunction() == &F &&
                      AI->isStaticAlloca() && !isFunctionRecursive(&F);
        } else if (const auto *GV = dyn_cast_or_null<GlobalVariable>(base)) {
          if ((GV->isDeclaration() &&
               !isKnownPosixExternalGlobal(GV->getName())) ||
              GV->isInterposable() || GV->hasExternalWeakLinkage()) {
            out.targets.clear();
            return out;
          }
          rid = getOrCreateValueRegion(GV, nullptr, false);
          singleton = (uniqueDirectBase == GV);
        } else if (const auto *CB = dyn_cast_or_null<CallBase>(base)) {
          rid = getOrCreateValueRegion(CB, CB->getFunction(), false);
          singleton = (uniqueDirectBase == CB) && CB->getFunction() == &F &&
                      !isBlockInLoop(CB->getParent()) &&
                      !isFunctionRecursive(&F);
        } else {
          out.targets.clear();
          return out;
        }

        RegionKey rk;
        rk.regionId = rid;
        if (uniqueDirectBase == base && rp.hasConstOffset && rp.offset >= 0) {
          rk.offset = rp.offset;
          rk.size = accessBytes;
          rk.isSummary = !singleton;
        } else {
          rk.offset = -1;
          rk.size = accessBytes;
          rk.isSummary = true;
        }
        out.targets.push_back(rk);
      }

      if (!out.targets.empty()) {
        std::sort(out.targets.begin(), out.targets.end());
        out.targets.erase(std::unique(out.targets.begin(), out.targets.end()),
                          out.targets.end());
        out.kind = AccessResolutionKind::ExactTargets;
      }
      return out;
    }

    std::vector<const Value *> pts;
    if (aa_->getPointsToSet(stripped, pts) && !pts.empty()) {
      for (const Value *tgt : pts) {
        const auto *base = tgt->stripPointerCasts();
        if (const auto *AI = dyn_cast<AllocaInst>(base)) {
          const uint32_t rid =
              getOrCreateValueRegion(AI, AI->getFunction(), false);
          RegionKey rk;
          rk.regionId = rid;
          rk.offset = -1;
          rk.size = accessBytes;
          rk.isSummary = true;
          out.targets.push_back(rk);
        } else if (const auto *GV = dyn_cast<GlobalVariable>(base)) {
          if (GV->isDeclaration()) {
            out.targets.clear();
            return out;
          }
          const uint32_t rid = getOrCreateValueRegion(GV, nullptr, false);
          RegionKey rk;
          rk.regionId = rid;
          rk.offset = -1;
          rk.size = accessBytes;
          rk.isSummary = true;
          out.targets.push_back(rk);
        } else if (const auto *CB = dyn_cast<CallBase>(base)) {
          const uint32_t rid =
              getOrCreateValueRegion(CB, CB->getFunction(), false);
          RegionKey rk;
          rk.regionId = rid;
          rk.offset = -1;
          rk.size = accessBytes;
          rk.isSummary = true;
          out.targets.push_back(rk);
        } else {
          out.targets.clear();
          return out;
        }
      }
      if (!out.targets.empty()) {
        std::sort(out.targets.begin(), out.targets.end());
        out.targets.erase(std::unique(out.targets.begin(), out.targets.end()),
                          out.targets.end());
        out.kind = AccessResolutionKind::ExactTargets;
        return out;
      }
    }
  }

  return out;
}

namespace {
using Fields = FunctionMemoryFootprint::Fields;
using Ids = std::unordered_set<uint32_t>;

bool touchesField(const RegionKey &key, bool unknown, const Ids &regions,
                  const Fields &spans) {
  if (unknown || !key.isValid())
    return true;
  if (!regions.count(key.regionId))
    return false;
  auto it = spans.find(key.regionId);
  if (it == spans.end())
    return true;
  return llvm::any_of(it->second,
                      [&](const RegionKey &field) { return field.overlaps(key); });
}

// The absence of a span list on a tracked object denotes a whole-object
// effect. Once widened, never reconstruct precise spans from a later edge.
bool addSpan(Ids &regions, Fields &spans, bool &unknown, RegionKey key) {
  if (unknown)
    return false;
  if (!key.isValid() || (!regions.count(key.regionId) && regions.size() >= 256)) {
    unknown = true;
    regions.clear();
    spans.clear();
    return true;
  }
  const bool inserted = regions.insert(key.regionId).second;
  if (key.isWholeObject())
    return spans.erase(key.regionId) || inserted;
  if (!inserted && !spans.count(key.regionId))
    return false;
  auto &fields = spans[key.regionId];
  // Strength is a property of a store, not of its possible write extent.
  key.isSummary = true;
  if (llvm::is_contained(fields, key))
    return false;
  if (fields.size() == 64)
    spans.erase(key.regionId);
  else
    fields.push_back(key);
  return true;
}

struct ObjectMapping {
  uint32_t actual;
  std::optional<int64_t> shift;
};

// Rebase a callee's byte spans at one callsite. In CI mode all graphs use
// the same nodes. CS uses different node IDs, and a formal may start at an
// interior field of its actual object.
struct FootprintEdge {
  const Function *caller;
  bool identity = true;
  bool complete = true;
  std::unordered_map<uint32_t, ObjectMapping> mapping;

  FootprintEdge(const HeapRegionOracle &oracle, const CallBase &call,
                const Function &callee)
      : caller(call.getFunction()) {
    auto *aa = oracle.getAliasAnalysis();
    auto *dsa = aa ? aa->getSeaDsaGlobalAnalysis() : nullptr;
    if (!dsa || dsa->kind() == seadsa::GlobalAnalysisKind::CONTEXT_INSENSITIVE)
      return;
    identity = false;
    if (!dsa->hasGraph(callee) || !dsa->hasGraph(*caller)) {
      complete = false;
      return;
    }
    auto &from = dsa->getGraph(callee);
    auto &to = dsa->getGraph(*caller);
    seadsa::SimulationMapper mapper;
    if (!mapCallCells(call, callee, from, to, mapper)) {
      complete = false;
      return;
    }
    auto origin = [&](const Function &fn, const seadsa::Node &node)
        -> std::optional<int64_t> {
      if (node.isOffsetCollapsed() || node.isArray())
        return std::nullopt;
      if (node.getAllocSites().size() != 1)
        return 0;
      return oracle.getSeaDsaObjectOrigin(fn, node);
    };
    for (const auto &node : from) {
      if (node.isForwarding())
        continue;
      auto cell = mapper.get(node);
      if (cell.isNull())
        continue;
      const auto formal = oracle.getSeaDsaRegionId(callee, node);
      const auto actual = oracle.getSeaDsaRegionId(*caller, *cell.getNode());
      if (!formal || !actual)
        continue;
      auto base = origin(callee, node);
      auto dest = origin(*caller, *cell.getNode());
      ObjectMapping m{*actual, std::nullopt};
      if (base && dest) {
        const __int128 shift = static_cast<__int128>(*base) + cell.getOffset() - *dest;
        if (shift >= INT64_MIN && shift <= INT64_MAX)
          m.shift = static_cast<int64_t>(shift);
      }
      auto [it, added] = mapping.emplace(*formal, m);
      if (!added && (it->second.actual != m.actual || it->second.shift != m.shift))
        complete = false;
    }
  }

  std::optional<RegionKey> translate(RegionKey key) const {
    if (!complete)
      return std::nullopt;
    if (identity)
      return key;
    auto it = mapping.find(key.regionId);
    if (it == mapping.end())
      return std::nullopt;
    const auto &mapped = it->second;
    key.regionId = mapped.actual;
    const __int128 off = static_cast<__int128>(key.offset) + mapped.shift.value_or(0);
    if (key.isWholeObject() || !mapped.shift || off < 0 || off > INT64_MAX)
      return RegionKey{key.regionId, -1, 0, true};
    key.offset = static_cast<int64_t>(off);
    return key;
  }
};
} // namespace

bool FunctionMemoryFootprint::mayRead(const RegionKey &key) const {
  return touchesField(key, readsUnknownMemory, readRegions, readFields);
}

bool FunctionMemoryFootprint::mayModify(const RegionKey &key) const {
  return touchesField(key, modifiesUnknownMemory, modifiedRegions, modifiedFields);
}

CallModRefEffect HeapRegionOracle::resolveModRef(const CallBase &CB) const {
  {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    auto it = resolveModRefCache_.find(&CB);
    if (it != resolveModRefCache_.end())
      return it->second;
  }
  CallModRefEffect eff = resolveModRefUncached(CB);
  {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    resolveModRefCache_.emplace(&CB, eff);
  }
  return eff;
}

CallModRefEffect
HeapRegionOracle::resolveModRefUncached(const CallBase &CB) const {
  CallModRefEffect eff;
  if (CB.isInlineAsm())
    return eff;

  auto extractConstCStr = [&](const Value *p) -> std::optional<StringRef> {
    if (!p)
      return std::nullopt;
    const Value *cur = p->stripPointerCasts();
    if (const auto *GEP = dyn_cast<GEPOperator>(cur)) {
      if (GEP->hasAllZeroIndices())
        cur = GEP->getPointerOperand()->stripPointerCasts();
    }
    const auto *GV = dyn_cast_or_null<GlobalVariable>(cur);
    if (!GV || !GV->isConstant() || !GV->hasInitializer())
      return std::nullopt;
    const auto *CDS = dyn_cast<ConstantDataSequential>(GV->getInitializer());
    if (!CDS || !CDS->isCString())
      return std::nullopt;
    return CDS->getAsCString();
  };

  auto applyKnownDeclMetadata = [&](const Function *fn) {
    if (!fn)
      return;
    const StringRef n = fn->getName();
    if (n == "strchr" || n == "strrchr" || n == "memchr" || n == "memrchr" ||
        n == "rawmemchr" || n == "__rawmemchr" || n == "strstr" ||
        n == "strcasestr" || n == "strpbrk" || n == "index" || n == "rindex") {
      eff.returnsAliasToArg0 = true;
      eff.returnsAliasSubpointer = true;
      eff.returnsArg0OrNull = true;
    } else if (n == "strlen" || n == "strnlen" || n == "wcslen") {
      eff.returnIntMin = 0;
    } else if (n == "snprintf" || n == "vsnprintf" ||
               n == "__snprintf_chk" || n == "__vsnprintf_chk") {
      eff.returnIntMin = -1;
    } else if (n == "fread" || n == "fread_unlocked") {
      eff.returnIntMin = 0;
      eff.returnIntMaxArgIdx = 2;
    } else if (n == "read" || n == "pread") {
      eff.returnIntMin = -1;
      eff.returnIntMaxArgIdx = 2;
    } else if (n == "getopt" || n == "rpl_getopt") {
      eff.returnIntMin = -1;
      eff.returnIntMax = 255;
    }
  };

  const Value *directCalleeOp0 =
      CB.getCalledOperand() ? CB.getCalledOperand()->stripPointerCasts()
                            : nullptr;
  const Function *directCallee0 = dyn_cast_or_null<Function>(directCalleeOp0);

  const Function *caller = CB.getFunction();
  if (isLifetimeOrDbgIntrinsic(&CB) || CB.doesNotAccessMemory() ||
      CB.onlyReadsMemory()) {
    eff.modifiesUnknownMemory = false;
    if (directCallee0)
      applyKnownDeclMetadata(directCallee0);
    return eff;
  }

  if (const auto *mem = dyn_cast<MemIntrinsic>(&CB)) {
    const auto bytes = memoryLength(*mem);
    if (bytes == 0) {
      eff.modifiesUnknownMemory = false;
      return eff;
    }
    auto ra = resolveAccess(*caller, &CB, mem->getRawDest(), bytes.value_or(0));
    if (ra.kind == AccessResolutionKind::ExactTargets) {
      eff.modifiesUnknownMemory = false;
      eff.modifiedRegions = std::move(ra.targets);
    }
    return eff;
  }

  const TargetLibraryInfo *tli =
      (aa_ && aa_->getTargetLibraryInfo())
          ? &const_cast<llvm::TargetLibraryInfoWrapperPass *>(
                 aa_->getTargetLibraryInfo())
                 ->getTLI(*caller)
          : nullptr;
  const seadsa::AllocWrapInfo *awi =
      aa_ ? aa_->getSeaDsaAllocWrapInfo() : nullptr;

  const Value *directCalleeOp =
      CB.getCalledOperand() ? CB.getCalledOperand()->stripPointerCasts()
                            : nullptr;
  const Function *directCallee = dyn_cast_or_null<Function>(directCalleeOp);
  if (CB.getType()->isPointerTy() && tli && llvm::isAllocationFn(&CB, tli) &&
      !calleeIsReallocator(directCallee, specs_)) {
    eff.modifiesUnknownMemory = false;
    eff.returnsFreshAllocation = true;
    eff.returnsZeroInitialized =
        calleeIsCallocLike(directCallee, CB, tli, specs_);
    eff.freshAllocSizeBytes =
        getConstantAllocationSize(&CB, dl_, tli, specs_, awi);
    return eff;
  }

  const auto rct = resolveCallTargets(CB);
  if (rct.isClosed && rct.targets.empty()) {
    eff.modifiesUnknownMemory = false;
    return eff;
  }
  if (rct.isClosed && rct.targets.size() == 1) {
    const Function *callee = rct.targets.front();
    if (callee->isDeclaration()) {
      if (CB.getType()->isPointerTy() &&
          functionMayAllocateExternally(callee, awi, specs_)) {
        eff.modifiesUnknownMemory = false;
        eff.returnsFreshAllocation = true;
        eff.returnsZeroInitialized =
            calleeIsCallocLike(callee, CB, tli, specs_);
        eff.freshAllocSizeBytes =
            getConstantAllocationSize(&CB, dl_, tli, specs_, awi);
        return eff;
      }
      if (isVerificationNoEffectHelper(callee->getName())) {
        eff.modifiesUnknownMemory = false;
        return eff;
      }

      // Explicit POSIX & standard C library models (sound ModRef + return facts)
      {
        const StringRef cname = callee->getName();
        applyKnownDeclMetadata(callee);

        auto addWholeTargets = [&](const Value *ptr, bool &resolvedAll) {
          if (!ptr || !ptr->getType()->isPointerTy()) {
            resolvedAll = false;
            return;
          }
          const Value *st = ptr->stripPointerCasts();
          if (isa<ConstantPointerNull>(st))
            return;
          auto ra = resolveAccess(*caller, &CB, ptr, 0);
          if (ra.kind == AccessResolutionKind::NullOnly)
            return;
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            for (const RegionKey &k : ra.targets) {
              RegionKey whole = k;
              whole.offset = -1;
              whole.size = 0;
              eff.modifiedRegions.push_back(whole);
            }
            return;
          }
          resolvedAll = false;
        };

        if (calleeIsReallocator(callee, specs_)) {
          eff.returnsFreshAllocation = CB.getType()->isPointerTy();
          eff.returnsZeroInitialized = false;
          eff.freshAllocSizeBytes =
              getConstantAllocationSize(&CB, dl_, tli, specs_, awi);
          bool oldResolved = true;
          if (CB.arg_size() >= 1)
            addWholeTargets(CB.getArgOperand(0), oldResolved);
          eff.modifiesUnknownMemory = !oldResolved;
          return eff;
        }

        if (cname == "strchr" || cname == "strrchr" || cname == "memchr" ||
            cname == "memrchr" || cname == "rawmemchr" ||
            cname == "__rawmemchr" || cname == "strstr" ||
            cname == "strcasestr" || cname == "strpbrk" || cname == "index" ||
            cname == "rindex" || cname == "strlen" || cname == "strnlen" ||
            cname == "wcslen" || cname == "strcmp" || cname == "strncmp" ||
            cname == "strcasecmp" || cname == "strncasecmp" ||
            cname == "memcmp" || cname == "bcmp" || cname == "strspn" ||
            cname == "strcspn" || cname == "atoi" || cname == "atol" ||
            cname == "atoll" || cname == "atof" ||
            cname == "__errno_location" || cname == "__error" ||
            cname == "__ctype_b_loc" || cname == "__ctype_tolower_loc" ||
            cname == "__ctype_toupper_loc" || cname == "isdigit" ||
            cname == "isalpha" || cname == "isalnum" || cname == "isspace" ||
            cname == "isupper" || cname == "islower" || cname == "isprint" ||
            cname == "iscntrl" || cname == "isxdigit" || cname == "ispunct" ||
            cname == "isgraph" || cname == "isblank" || cname == "tolower" ||
            cname == "toupper" || cname == "ferror" || cname == "feof" ||
            cname == "fileno" || cname == "puts" || cname == "fputs" ||
            cname == "fputc" || cname == "putc" || cname == "putchar" ||
            cname == "fwrite") {
          eff.modifiesUnknownMemory = false;
          return eff;
        }

        if (cname == "strtol" || cname == "strtoll" || cname == "strtoul" ||
            cname == "strtoull" || cname == "strtoimax" || cname == "strtoumax" ||
            cname == "strtod" || cname == "strtof" || cname == "strtold") {
          bool ok = true;
          if (CB.arg_size() >= 2)
            addWholeTargets(CB.getArgOperand(1), ok);
          eff.modifiesUnknownMemory = !ok;
          return eff;
        }

        if ((cname == "fgets" || cname == "fgets_unlocked") &&
            CB.arg_size() >= 1) {
          bool ok = true;
          addWholeTargets(CB.getArgOperand(0), ok);
          eff.modifiesUnknownMemory = !ok;
          eff.returnsAliasToArg0 = true;
          eff.returnsArg0OrNull = true;
          return eff;
        }

        if ((cname == "fread" || cname == "fread_unlocked") &&
            CB.arg_size() >= 1) {
          bool ok = true;
          addWholeTargets(CB.getArgOperand(0), ok);
          eff.modifiesUnknownMemory = !ok;
          return eff;
        }

        if ((cname == "read" || cname == "pread") && CB.arg_size() >= 2) {
          bool ok = true;
          addWholeTargets(CB.getArgOperand(1), ok);
          eff.modifiesUnknownMemory = !ok;
          return eff;
        }

        if ((cname == "stat" || cname == "fstat" || cname == "lstat" ||
             cname == "stat64" || cname == "fstat64" || cname == "lstat64") &&
            CB.arg_size() >= 2) {
          bool ok = true;
          addWholeTargets(CB.getArgOperand(1), ok);
          eff.modifiesUnknownMemory = !ok;
          return eff;
        }

        if ((cname == "memcpy" || cname == "__memcpy_chk" ||
             cname == "memmove" || cname == "__memmove_chk" ||
             cname == "memset" || cname == "__memset_chk" ||
             cname == "strcpy" || cname == "__strcpy_chk" ||
             cname == "strncpy" || cname == "__strncpy_chk" ||
             cname == "strcat" || cname == "__strcat_chk" ||
             cname == "strncat" || cname == "__strncat_chk" ||
             cname == "bzero") &&
            CB.arg_size() >= 1) {
          bool ok = true;
          addWholeTargets(CB.getArgOperand(0), ok);
          eff.modifiesUnknownMemory = !ok;
          if (CB.getType()->isPointerTy()) {
            eff.returnsAliasToArg0 = true;
            eff.returnsArg0OrNull = false;
          }
          return eff;
        }

        auto fmtSafeNoPercentN = [&](unsigned fmtArgIdx) -> bool {
          if (fmtArgIdx >= CB.arg_size())
            return false;
          auto fmt = extractConstCStr(CB.getArgOperand(fmtArgIdx));
          return fmt.has_value() && !fmt->contains("%n");
        };

        if ((cname == "snprintf" || cname == "vsnprintf" || cname == "sprintf") &&
            CB.arg_size() >= 2) {
          const unsigned fmtIdx = (cname == "sprintf") ? 1u : 2u;
          if (fmtSafeNoPercentN(fmtIdx)) {
            bool ok = true;
            addWholeTargets(CB.getArgOperand(0), ok);
            eff.modifiesUnknownMemory = !ok;
            return eff;
          }
        } else if ((cname == "__snprintf_chk" || cname == "__vsnprintf_chk" ||
                    cname == "__sprintf_chk") &&
                   CB.arg_size() >= 4) {
          const unsigned fmtIdx = (cname == "__sprintf_chk") ? 3u : 4u;
          if (fmtSafeNoPercentN(fmtIdx)) {
            bool ok = true;
            addWholeTargets(CB.getArgOperand(0), ok);
            eff.modifiesUnknownMemory = !ok;
            return eff;
          }
        } else if ((cname == "printf" || cname == "vprintf") &&
                   fmtSafeNoPercentN(0)) {
          eff.modifiesUnknownMemory = false;
          return eff;
        } else if ((cname == "fprintf" || cname == "vfprintf" ||
                    cname == "__printf_chk") &&
                   fmtSafeNoPercentN(1)) {
          eff.modifiesUnknownMemory = false;
          return eff;
        } else if ((cname == "__fprintf_chk" || cname == "error") &&
                   fmtSafeNoPercentN(2)) {
          eff.modifiesUnknownMemory = false;
          return eff;
        } else if (cname == "error_at_line" && fmtSafeNoPercentN(4)) {
          eff.modifiesUnknownMemory = false;
          return eff;
        }

        if (cname == "getopt" || cname == "rpl_getopt" ||
            cname == "getopt_long" || cname == "rpl_getopt_long" ||
            cname == "getopt_long_only" || cname == "rpl_getopt_long_only") {
          for (const char *gname : {"optind", "optarg", "optopt", "opterr"}) {
            if (const GlobalVariable *GV = module_.getGlobalVariable(gname)) {
              if (!GV->isDeclaration() ||
                  isKnownPosixExternalGlobal(GV->getName())) {
                uint64_t gBytes = 0;
                if (auto sz = getFixedTypeAllocBytes(GV->getValueType(), dl_))
                  gBytes = *sz;
                ResolvedAccess gra =
                    resolveAccess(*caller, &CB, GV, gBytes, GV->getValueType());
                if (gra.kind == AccessResolutionKind::ExactTargets) {
                  for (const RegionKey &k : gra.targets) {
                    RegionKey whole = k;
                    whole.offset = -1;
                    whole.size = 0;
                    eff.modifiedRegions.push_back(whole);
                  }
                  if (StringRef(gname) == "optind" && gra.canStrongUpdate()) {
                    eff.updatesOptind = true;
                    eff.optindRegion = gra.targets.front();
                  }
                } else if (auto grid = getGlobalRegionId(GV)) {
                  eff.modifiedRegions.push_back(RegionKey{*grid, -1, 0, true});
                }
              }
            }
          }
          bool argsOk = true;
          if (CB.arg_size() >= 2) {
            const Value *argvV = CB.getArgOperand(1)->stripPointerCasts();
            if (!isa<Argument>(argvV))
              addWholeTargets(CB.getArgOperand(1), argsOk);
          }
          const bool isLong = cname.contains("long");
          if (isLong && CB.arg_size() >= 5) {
            addWholeTargets(CB.getArgOperand(4), argsOk);
          }
          eff.modifiesUnknownMemory = !argsOk;
          return eff;
        }
      }
      if (specs_) {
        if (specs_->isDeallocator(callee) || specs_->isNoEffect(callee) ||
            specs_->isExitFunction(callee)) {
          eff.modifiesUnknownMemory = false;
          return eff;
        }
        auto cats = specs_->getCategories(callee);
        if (cats.count(lotus::alias::FunctionCategory::MemoryCompare) ||
            cats.count(lotus::alias::FunctionCategory::MathFunction)) {
          eff.modifiesUnknownMemory = false;
          return eff;
        }
        auto mr = specs_->getModRefInfo(callee);
        if (!mr.modifiedArgs.empty() && !mr.modifiesReturn) {
          bool allResolved = true;
          for (int idx : mr.modifiedArgs) {
            if (idx < 0 || static_cast<unsigned>(idx) >= CB.arg_size()) {
              allResolved = false;
              break;
            }
            const Value *argPtr = CB.getArgOperand(static_cast<unsigned>(idx));
            if (!argPtr->getType()->isPointerTy())
              continue;
            auto ra = resolveAccess(*caller, &CB, argPtr, 0);
            if (ra.kind != AccessResolutionKind::ExactTargets) {
              allResolved = false;
              break;
            }
            for (const RegionKey &k : ra.targets) {
              RegionKey whole = k;
              whole.offset = -1;
              whole.size = 0;
              eff.modifiedRegions.push_back(whole);
            }
          }
          if (allResolved) {
            eff.modifiesUnknownMemory = false;
            return eff;
          }
        }
      }
      // Unmodeled external call: can touch globals and escaped pointers, but not
      // provably stack-confined locals.
      eff.modifiesUnknownMemory = true;
      eff.modifiesEscapedOrGlobals = true;
      return eff;
    }

    // Defined callee: recognize pure allocator wrappers first, then SeaDsa ModRef.
    if (!isFunctionRecursive(callee)) {
      DefinedAllocWrapperInfo wi =
          inspectDefinedAllocWrapper(callee, dl_, tli, specs_, awi);
      if (wi.valid) {
        eff.modifiesUnknownMemory = false;
        eff.returnsFreshAllocation = true;
        eff.returnsZeroInitialized = wi.zeroInit;
        eff.freshAllocSizeBytes = evaluateWrapperAllocSize(CB, wi);
        return eff;
      }
    }

    // Defined callee: try SeaDsa interprocedural ModRef summary if available,
    // after verifying no uninlined indirect calls, inline asm, or unmodeled
    // external calls inside the callee's transitive call graph can mutate
    // memory unseen by `calleeG`.
    auto calleeMayExecuteOpaqueCalls = [&](const Function *root) -> bool {
      SmallPtrSet<const Function *, 16> seenFns;
      SmallVector<const Function *, 16> fnWork;
      seenFns.insert(root);
      fnWork.push_back(root);
      unsigned inspected = 0;
      while (!fnWork.empty()) {
        const Function *fn = fnWork.pop_back_val();
        if (!fn || fn->isDeclaration() || fn->empty())
          continue;
        if (++inspected > 128)
          return true;
        for (const BasicBlock &BB : *fn) {
          for (const Instruction &I : BB) {
            const auto *subCB = dyn_cast<CallBase>(&I);
            if (!subCB)
              continue;
            if (isLifetimeOrDbgIntrinsic(subCB) ||
                subCB->doesNotAccessMemory() || subCB->onlyReadsMemory()) {
              continue;
            }
            if (subCB->isInlineAsm())
              return true;
            if (isa<MemIntrinsic>(subCB))
              continue;
            const auto subRct = resolveCallTargets(*subCB);
            if (!subRct.isClosed)
              return true;
            // Indirect calls in BottomUp `calleeG` are typically not inlined
            // into `callee` when resolved only through caller arguments.
            if (subCB->isIndirectCall()) {
              for (const Function *tgt : subRct.targets) {
                if (!tgt ||
                    (!tgt->doesNotAccessMemory() && !tgt->onlyReadsMemory()))
                  return true;
              }
              continue;
            }
            for (const Function *tgt : subRct.targets) {
              if (!tgt)
                return true;
              if (tgt->isDeclaration()) {
                if ((subCB->getType()->isPointerTy() &&
                     ((tli && llvm::isAllocationFn(subCB, tli) &&
                       !calleeIsReallocator(tgt, specs_)) ||
                      functionMayAllocateExternally(tgt, awi, specs_))) ||
                    isVerificationNoEffectHelper(tgt->getName()) ||
                    llvm::isFreeCall(subCB, tli)) {
                  continue;
                }
                if (specs_ &&
                    (specs_->isDeallocator(tgt) || specs_->isNoEffect(tgt) ||
                     specs_->isExitFunction(tgt) ||
                     specs_->getCategories(tgt).count(
                         lotus::alias::FunctionCategory::MemoryCompare) ||
                     specs_->getCategories(tgt).count(
                         lotus::alias::FunctionCategory::MathFunction))) {
                  continue;
                }
                return true;
              }
              if (seenFns.insert(tgt).second)
                fnWork.push_back(tgt);
            }
          }
        }
      }
      return false;
    };

    if (seadsa_ && seadsa_->hasGraph(*caller) && seadsa_->hasGraph(*callee) &&
        !calleeMayExecuteOpaqueCalls(callee)) {
      const auto &fp = getTransitiveFunctionFootprint(*callee);
      const FootprintEdge edge(*this, CB, *callee);
      if (edge.complete && !fp.modifiesUnknownMemory) {
        auto append = [&](RegionKey key) {
          const auto actual = edge.translate(key);
          if (!actual)
            return false;
          eff.modifiedRegions.push_back(*actual);
          return true;
        };
        for (uint32_t id : fp.modifiedRegions) {
          if (isLocalAllocaOf(id, *callee))
            continue;
          const auto it = fp.modifiedFields.find(id);
          if (it == fp.modifiedFields.end()) {
            if (!append({id, -1, 0, true}))
              return CallModRefEffect{};
          } else if (!llvm::all_of(it->second, append)) {
            return CallModRefEffect{};
          }
        }
        eff.modifiesUnknownMemory = false;
        if (CB.getType()->isPointerTy() &&
            functionMayAllocateExternally(callee, awi, specs_)) {
          eff.returnsFreshAllocation = true;
          eff.returnsZeroInitialized =
              calleeIsCallocLike(callee, CB, tli, specs_);
          eff.freshAllocSizeBytes =
              getConstantAllocationSize(&CB, dl_, tli, specs_, awi);
        }
        return eff;
      }
    } else if (const AndersenAAResult *andersenAA =
                   (aa_ && aa_->isInitialized()) ? aa_->getAndersenAA()
                                                 : nullptr) {
      const Andersen &anders = andersenAA->getAndersen();
      bool callArgsOk = true;
      if (caller) {
        for (const Use &arg : CB.args()) {
          const Value *av = arg.get();
          if (!av || !av->getType()->isPointerTy())
            continue;
          if (sparrowValueDependsOnEmptyArg(*caller, av)) {
            callArgsOk = false;
            break;
          }
          Andersen::PointsToInfo argInfo;
          if (!anders.getPointsToInfo(av, argInfo) ||
              (!andersenAA->isContextSensitive() && argInfo.hasEmptyPts) ||
              (argInfo.tracked && !argInfo.containsNull &&
               !argInfo.containsUniversal && !argInfo.containsUnidentified &&
               argInfo.targets.empty())) {
            callArgsOk = false;
            break;
          }
        }
      }
      if (callArgsOk) {
        const SparrowModSummary &summary = getOrComputeSparrowModSummary(callee);
        if (summary.safe) {
          for (const Value *obj : summary.modifiedObjects) {
            uint32_t rid = 0;
            if (const auto *GV = dyn_cast<GlobalVariable>(obj)) {
              rid = getOrCreateValueRegion(GV, nullptr, false);
            } else if (const auto *AI = dyn_cast<AllocaInst>(obj)) {
              if (AI->getFunction() != caller)
                continue;
              rid = getOrCreateValueRegion(AI, AI->getFunction(), false);
            } else if (const auto *allocCB = dyn_cast<CallBase>(obj)) {
              rid = getOrCreateValueRegion(allocCB, allocCB->getFunction(),
                                           false);
            }
            if (rid != 0)
              eff.modifiedRegions.push_back(RegionKey{rid, -1, 0, true});
          }
          std::sort(eff.modifiedRegions.begin(), eff.modifiedRegions.end());
          eff.modifiedRegions.erase(
              std::unique(eff.modifiedRegions.begin(),
                          eff.modifiedRegions.end()),
              eff.modifiedRegions.end());
          eff.modifiesUnknownMemory = false;
          if (CB.getType()->isPointerTy() &&
              functionMayAllocateExternally(callee, awi, specs_)) {
            eff.returnsFreshAllocation = true;
            eff.returnsZeroInitialized =
                calleeIsCallocLike(callee, CB, tli, specs_);
            eff.freshAllocSizeBytes =
                getConstantAllocationSize(&CB, dl_, tli, specs_, awi);
          }
          return eff;
        }
      }
    }
  } else if (rct.isClosed && !rct.targets.empty()) {
    const AndersenAAResult *andersenAA =
        (aa_ && aa_->isInitialized()) ? aa_->getAndersenAA() : nullptr;
    bool allSafe = true;
    std::vector<RegionKey> multiMods;
    if (andersenAA && caller) {
      const Andersen &anders = andersenAA->getAndersen();
      for (const Use &arg : CB.args()) {
        const Value *av = arg.get();
        if (!av || !av->getType()->isPointerTy())
          continue;
        if (sparrowValueDependsOnEmptyArg(*caller, av)) {
          allSafe = false;
          break;
        }
        Andersen::PointsToInfo argInfo;
        if (!anders.getPointsToInfo(av, argInfo) ||
            (!andersenAA->isContextSensitive() && argInfo.hasEmptyPts) ||
            (argInfo.tracked && !argInfo.containsNull &&
             !argInfo.containsUniversal && !argInfo.containsUnidentified &&
             argInfo.targets.empty())) {
          allSafe = false;
          break;
        }
      }
    }
    for (const Function *cand : rct.targets) {
      if (!allSafe)
        break;
      if (!cand || cand->isDeclaration()) {
        if (!functionMayAllocateExternally(cand, awi, specs_) &&
            !(cand && isVerificationNoEffectHelper(cand->getName())) &&
            (!specs_ || (!specs_->isDeallocator(cand) &&
                         !specs_->isNoEffect(cand) &&
                         !specs_->isExitFunction(cand)))) {
          allSafe = false;
          break;
        }
        continue;
      }
      if (andersenAA) {
        const SparrowModSummary &summary = getOrComputeSparrowModSummary(cand);
        if (summary.safe) {
          for (const Value *obj : summary.modifiedObjects) {
            uint32_t rid = 0;
            if (const auto *GV = dyn_cast<GlobalVariable>(obj)) {
              rid = getOrCreateValueRegion(GV, nullptr, false);
            } else if (const auto *AI = dyn_cast<AllocaInst>(obj)) {
              if (AI->getFunction() != caller)
                continue;
              rid = getOrCreateValueRegion(AI, AI->getFunction(), false);
            } else if (const auto *allocCB = dyn_cast<CallBase>(obj)) {
              rid = getOrCreateValueRegion(allocCB, allocCB->getFunction(),
                                           false);
            }
            if (rid != 0)
              multiMods.push_back(RegionKey{rid, -1, 0, true});
          }
          continue;
        }
      }
      // Defined candidate in closed indirect set: conservatively fail over.
      allSafe = false;
      break;
    }
    if (allSafe) {
      std::sort(multiMods.begin(), multiMods.end());
      multiMods.erase(std::unique(multiMods.begin(), multiMods.end()),
                      multiMods.end());
      eff.modifiedRegions = std::move(multiMods);
      eff.modifiesUnknownMemory = false;
      return eff;
    }
  }

  eff.modifiesUnknownMemory = true;
  eff.modifiesEscapedOrGlobals = true;
  return eff;
}

ResolvedCallTargets
HeapRegionOracle::resolveCallTargets(const CallBase &CB) const {
  ResolvedCallTargets out;
  if (CB.isInlineAsm()) {
    out.isClosed = true;
    return out;
  }

  const seadsa::DsaCallSite dsaCS(CB);
  if (const Function *direct = dsaCS.getCallee()) {
    out.isClosed = true;
    out.targets.push_back(direct);
    return out;
  }

  if (aa_ && aa_->isInitialized()) {
    if (seadsa::CompleteCallGraphAnalysis *ccg =
            aa_->getSeaDsaCompleteCallGraph()) {
      auto &mutCB = const_cast<CallBase &>(CB);
      if (ccg->isComplete(mutCB)) {
        SmallPtrSet<const Function *, 16> seen;
        for (auto it = ccg->begin(mutCB), et = ccg->end(mutCB); it != et;
             ++it) {
          if (const Function *F = *it) {
            if (seen.insert(F).second)
              out.targets.push_back(F);
          }
        }
        out.isClosed = true;
        return out;
      }
    }
    if (const AndersenAAResult *andersenAA = aa_->getAndersenAA()) {
      const Value *calledVal = CB.getCalledOperand();
      const Function *caller = CB.getFunction();
      if (calledVal && calledVal->getType()->isPointerTy() &&
          (!caller || !sparrowValueDependsOnEmptyArg(*caller, calledVal))) {
        Andersen::PointsToInfo ptsInfo;
        if (andersenAA->getPointsToInfo(calledVal, ptsInfo) &&
            ptsInfo.tracked && !ptsInfo.containsUniversal &&
            !ptsInfo.containsUnidentified &&
            (andersenAA->isContextSensitive() || !ptsInfo.hasEmptyPts) &&
            (!ptsInfo.targets.empty() || ptsInfo.containsNull)) {
          bool allFunctions = true;
          SmallPtrSet<const Function *, 16> seen;
          std::vector<const Function *> cands;
          for (const Value *v : ptsInfo.targets) {
            const auto *F =
                v ? dyn_cast_or_null<Function>(v->stripPointerCasts()) : nullptr;
            if (!F) {
              allFunctions = false;
              break;
            }
            if (seen.insert(F).second)
              cands.push_back(F);
          }
          if (allFunctions) {
            out.targets = std::move(cands);
            out.isClosed = true;
            return out;
          }
        }
      }
    }
  }

  // Fallback: collect compatible address-taken functions in the module.
  out.isClosed = false;
  const FunctionType *callFTy = CB.getFunctionType();
  for (const Function &F : module_) {
    if (F.isDeclaration() || F.empty() || !F.hasAddressTaken())
      continue;
    if (!callFTy->isVarArg() && !F.isVarArg() &&
        F.arg_size() != CB.arg_size())
      continue;
    out.targets.push_back(&F);
  }
  return out;
}

std::optional<ConstantScalarInit> HeapRegionOracle::extractConstantAt(
    const GlobalVariable *GV, int64_t byteOffset, uint64_t readBytes,
    const Type *expectedType) const {
  if (!GV || GV->isDeclaration() || !GV->hasInitializer() ||
      GV->isExternallyInitialized() || GV->isInterposable() ||
      byteOffset < 0 || readBytes == 0) {
    return std::nullopt;
  }

  const Constant *init = GV->getInitializer();
  const uint64_t uoff = static_cast<uint64_t>(byteOffset);

  if (expectedType && expectedType->isPointerTy()) {
    if (const Constant *sub = findSubConstantAtExactOffset(
            init, dl_, uoff, const_cast<Type *>(expectedType))) {
      const Value *s = sub->stripPointerCasts();
      if (isa<ConstantPointerNull>(s)) {
        ConstantScalarInit out;
        out.kind = ConstantScalarInit::Kind::NullPointer;
        return out;
      }
      if (isa<GlobalValue>(s)) {
        ConstantScalarInit out;
        out.kind = ConstantScalarInit::Kind::Pointer;
        out.ptrTarget = s;
        return out;
      }
    }
    return std::nullopt;
  }

  if (readBytes > 8)
    return std::nullopt;
  SmallVector<uint8_t, 8> bytes(readBytes, 0);
  if (!extractBytesFromConstant(init, dl_, uoff, readBytes, bytes))
    return std::nullopt;

  uint64_t val = 0;
  for (uint64_t i = 0; i < readBytes; ++i) {
    const uint64_t shift =
        dl_.isLittleEndian() ? (i * 8) : ((readBytes - 1 - i) * 8);
    val |= static_cast<uint64_t>(bytes[i]) << shift;
  }
  unsigned bitWidth = static_cast<unsigned>(readBytes * 8);
  if (expectedType && expectedType->isIntegerTy()) {
    const unsigned intBits = expectedType->getIntegerBitWidth();
    if (intBits > 0 && intBits <= 64) {
      bitWidth = intBits;
      if (bitWidth < 64)
        val &= ((uint64_t(1) << bitWidth) - 1);
    }
  }

  ConstantScalarInit out;
  out.kind = ConstantScalarInit::Kind::Integer;
  out.intVal = APInt(bitWidth, val);
  return out;
}

std::optional<ConstantScalarInit>
HeapRegionOracle::lookupConstantGlobalValue(const GlobalVariable *GV,
                                            int64_t byteOffset,
                                            uint64_t readBytes,
                                            const Type *expectedType) const {
  if (!GV || !GV->isConstant())
    return std::nullopt;
  return extractConstantAt(GV, byteOffset, readBytes, expectedType);
}

std::optional<ConstantScalarInit>
HeapRegionOracle::lookupEntryGlobalValue(const GlobalVariable *GV,
                                         int64_t byteOffset,
                                         uint64_t readBytes,
                                         const Type *expectedType) const {
  if (hasGlobalCtors_)
    return std::nullopt;
  return extractConstantAt(GV, byteOffset, readBytes, expectedType);
}

std::optional<ConstantScalarInit>
HeapRegionOracle::lookupGlobalInitForRegion(const RegionKey &key,
                                            bool atProgramEntry,
                                            const Type *expectedType) const {
  const RegionMeta *meta = getRegionMeta(key.regionId);
  if (!meta || !meta->canonicalAlloc)
    return std::nullopt;
  const auto *GV = dyn_cast<GlobalVariable>(meta->canonicalAlloc);
  if (!GV)
    return std::nullopt;
  if (GV->isConstant())
    return lookupConstantGlobalValue(GV, key.offset, key.size, expectedType);
  if (atProgramEntry)
    return lookupEntryGlobalValue(GV, key.offset, key.size, expectedType);
  return std::nullopt;
}

std::optional<std::pair<int64_t, int64_t>>
HeapRegionOracle::lookupConstantGlobalArrayRange(
    uint32_t regionId, const Type *expectedScalarType) const {
  if (!expectedScalarType || !expectedScalarType->isIntegerTy() ||
      expectedScalarType->getIntegerBitWidth() == 0 ||
      expectedScalarType->getIntegerBitWidth() > 64) {
    return std::nullopt;
  }
  const RegionMeta *meta = getRegionMeta(regionId);
  if (!meta || !meta->canonicalAlloc)
    return std::nullopt;
  const auto *GV = dyn_cast<GlobalVariable>(meta->canonicalAlloc);
  if (!GV || !GV->isConstant() || GV->isDeclaration() ||
      !GV->hasInitializer()) {
    return std::nullopt;
  }
  const Constant *init = GV->getInitializer();
  if (!init)
    return std::nullopt;
  const unsigned bw = expectedScalarType->getIntegerBitWidth();
  auto ciToI64 = [&](const ConstantInt *CI) -> std::optional<int64_t> {
    if (!CI || CI->getBitWidth() != bw)
      return std::nullopt;
    if (bw == 1)
      return CI->isZero() ? int64_t{0} : int64_t{1};
    return CI->getSExtValue();
  };

  if (isa<ConstantAggregateZero>(init))
    return std::make_pair(int64_t{0}, int64_t{0});

  if (const auto *CDS = dyn_cast<ConstantDataSequential>(init)) {
    if (CDS->getElementType() != expectedScalarType)
      return std::nullopt;
    const unsigned n = CDS->getNumElements();
    if (n == 0 || n > 4096)
      return std::nullopt;
    int64_t minV = std::numeric_limits<int64_t>::max();
    int64_t maxV = std::numeric_limits<int64_t>::min();
    for (unsigned i = 0; i < n; ++i) {
      auto v = ciToI64(dyn_cast<ConstantInt>(CDS->getElementAsConstant(i)));
      if (!v)
        return std::nullopt;
      minV = std::min(minV, *v);
      maxV = std::max(maxV, *v);
    }
    return std::make_pair(minV, maxV);
  }

  if (const auto *CA = dyn_cast<ConstantArray>(init)) {
    if (CA->getType()->getElementType() != expectedScalarType)
      return std::nullopt;
    const unsigned n = CA->getNumOperands();
    if (n == 0 || n > 4096)
      return std::nullopt;
    int64_t minV = std::numeric_limits<int64_t>::max();
    int64_t maxV = std::numeric_limits<int64_t>::min();
    for (unsigned i = 0; i < n; ++i) {
      auto v = ciToI64(dyn_cast<ConstantInt>(CA->getOperand(i)));
      if (!v)
        return std::nullopt;
      minV = std::min(minV, *v);
      maxV = std::max(maxV, *v);
    }
    return std::make_pair(minV, maxV);
  }

  return std::nullopt;
}

PointerObjectFacts
HeapRegionOracle::getPointerObjectFacts(const Function &F,
                                        const Value *ptr) const {
  if (!ptr || !ptr->getType()->isPointerTy())
    return {};
  const PtrFactsCacheKey key{&F, ptr};
  {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    auto it = pointerFactsCache_.find(key);
    if (it != pointerFactsCache_.end())
      return it->second;
  }
  PointerObjectFacts facts = getPointerObjectFactsUncached(F, ptr);
  {
    std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
    pointerFactsCache_.emplace(key, facts);
  }
  return facts;
}

namespace {
// Keep (allocation size, byte offset) paired until after a pointer merge.
// Joining them independently loses, for example, the four remaining bytes
// common to select(a + 4, b + 60) for objects of size 8 and 64.
std::optional<uint64_t> mergedRemainingBytes(
    const Value *ptr, const DataLayout &dl, const TargetLibraryInfo *tli,
    const lotus::alias::AliasSpecManager *specs, const seadsa::AllocWrapInfo *awi,
    bool followFormals) {
  SmallVector<std::pair<const Value *, uint64_t>, 8> work{{ptr, 0}};
  std::optional<uint64_t> minimum;
  // Bound both fanout and cycles. An incomplete traversal proves nothing.
  unsigned budget = 64;
  while (!work.empty()) {
    if (work.size() > budget)
      return std::nullopt;
    --budget;
    auto [value, offset] = work.pop_back_val();
    if (!value->getType()->isPointerTy() ||
        value->getType()->getPointerAddressSpace() != 0)
      return std::nullopt;
    if (const auto *cast = dyn_cast<BitCastOperator>(value)) {
      work.emplace_back(cast->getOperand(0), offset);
    } else if (const auto *gep = dyn_cast<GEPOperator>(value)) {
      APInt delta(dl.getIndexTypeSizeInBits(gep->getPointerOperandType()), 0);
      if (!gep->accumulateConstantOffset(dl, delta) || delta.isNegative() ||
          delta.getActiveBits() > 63 ||
          delta.getZExtValue() > UINT64_MAX - offset)
        return std::nullopt;
      work.emplace_back(gep->getPointerOperand(), offset + delta.getZExtValue());
    } else if (const auto *sel = dyn_cast<SelectInst>(value)) {
      work.emplace_back(sel->getTrueValue(), offset);
      work.emplace_back(sel->getFalseValue(), offset);
    } else if (const auto *phi = dyn_cast<PHINode>(value)) {
      if (phi->getNumIncomingValues() > budget)
        return std::nullopt;
      for (const Value *incoming : phi->incoming_values())
        work.emplace_back(incoming, offset);
    } else if (const auto *arg = dyn_cast<Argument>(value)) {
      // A local function with exclusively direct uses has a closed set of
      // actual arguments. Never infer bounds from just one observed caller.
      const Function *fn = arg->getParent();
      if (!followFormals || !fn->hasLocalLinkage() || fn->use_empty() ||
          arg->hasByValAttr())
        return std::nullopt;
      for (const Use &use : fn->uses()) {
        const auto *cb = dyn_cast<CallBase>(use.getUser());
        if (!cb || !cb->isCallee(&use) || cb->getCalledFunction() != fn ||
            arg->getArgNo() >= cb->arg_size() || work.size() >= budget)
          return std::nullopt;
        work.emplace_back(cb->getArgOperand(arg->getArgNo()), offset);
      }
    } else {
      if (const auto *gv = dyn_cast<GlobalVariable>(value))
        if (gv->isInterposable() || gv->hasExternalWeakLinkage())
          return std::nullopt;
      auto bytes = getConstantAllocationSize(value, dl, tli, specs, awi);
      if (!bytes || *bytes < offset)
        return std::nullopt;
      const uint64_t remaining = *bytes - offset;
      if (!minimum || remaining < *minimum)
        minimum = remaining;
    }
  }
  return minimum;
}
} // namespace

PointerObjectFacts
HeapRegionOracle::getPointerObjectFactsUncached(const Function &F,
                                                const Value *ptr) const {
  PointerObjectFacts facts;
  if (!ptr || !ptr->getType()->isPointerTy())
    return facts;

  const Value *stripped = ptr->stripPointerCasts();
  if (!stripped || isa<ConstantPointerNull>(stripped))
    return facts;

  const TargetLibraryInfo *tli =
      (aa_ && aa_->getTargetLibraryInfo())
          ? &const_cast<llvm::TargetLibraryInfoWrapperPass *>(
                 aa_->getTargetLibraryInfo())
                 ->getTLI(F)
          : nullptr;

  const RootedPointer rp = peelPointerRoot(stripped, dl_);
  const seadsa::AllocWrapInfo *awi =
      aa_ ? aa_->getSeaDsaAllocWrapInfo() : nullptr;
  if (rp.base && (isa<AllocaInst>(rp.base) || isa<GlobalVariable>(rp.base))) {
    const bool nonNullBase =
        isa<AllocaInst>(rp.base) ||
        (isa<GlobalVariable>(rp.base) &&
         !cast<GlobalVariable>(rp.base)->hasExternalWeakLinkage());
    if (nonNullBase)
      facts.mayBeNull = false;

    auto objSz = getConstantAllocationSize(rp.base, dl_, tli, specs_, awi);
    if (objSz.has_value() && rp.hasConstOffset && rp.offset >= 0 &&
        static_cast<uint64_t>(rp.offset) <= *objSz) {
      const uint64_t rem = *objSz - static_cast<uint64_t>(rp.offset);
      facts.knownValidObject = nonNullBase && rem > 0;
      facts.minRemainingBytes = rem;
      facts.exactRemainingBytes = rem;
      return facts;
    }
  } else if (const auto *CB = dyn_cast_or_null<CallBase>(rp.base)) {
    const Value *calleeOp =
        CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                               : nullptr;
    const Function *callee = dyn_cast_or_null<Function>(calleeOp);
    bool guaranteedNonNull =
        CB->hasRetAttr(Attribute::NonNull) ||
        CB->getRetDereferenceableBytes() > 0 ||
        (callee && (callee->hasRetAttribute(Attribute::NonNull) ||
                    callee->getAttributes().getRetDereferenceableBytes() > 0));
    if (!guaranteedNonNull && callee && !callee->isDeclaration() &&
        !isFunctionRecursive(callee)) {
      DefinedAllocWrapperInfo wi =
          inspectDefinedAllocWrapper(callee, dl_, tli, specs_, awi);
      if (wi.valid && wi.guaranteedNonNull)
        guaranteedNonNull = true;
    }
    if (guaranteedNonNull)
      facts.mayBeNull = false;

    auto objSz = getConstantAllocationSize(CB, dl_, tli, specs_, awi);
    if (objSz.has_value() && rp.hasConstOffset && rp.offset >= 0 &&
        static_cast<uint64_t>(rp.offset) <= *objSz) {
      const uint64_t rem = *objSz - static_cast<uint64_t>(rp.offset);
      facts.knownValidObject = guaranteedNonNull && rem > 0;
      facts.minRemainingBytes = rem;
      facts.exactRemainingBytes = rem;
      return facts;
    }
  }

  if (isa_and_nonnull<SelectInst>(rp.base) ||
      isa_and_nonnull<PHINode>(rp.base) || isa_and_nonnull<Argument>(rp.base)) {
    facts.minRemainingBytes = mergedRemainingBytes(
        ptr, dl_, tli, specs_, awi, scalarFunctions_.count(&F));
  }

  if (seadsa_ && seadsa_->hasGraph(F)) {
    seadsa::Graph &G =
        const_cast<seadsa::GlobalAnalysis *>(seadsa_)->getGraph(F);
    int64_t extra = 0;
    bool validExtra = true;
    const auto *found = G.findCell(*stripped);
    if (!found && rp.base) {
      found = G.findCell(*rp.base);
      extra = rp.offset;
      validExtra = rp.hasConstOffset;
    }
    if (found && !found->isNull()) {
      const auto &c = *found;
      const seadsa::Node *n = c.getNode();
      const auto &allocSites = n->getAllocSites();
      if (n->isArray() || n->isOffsetCollapsed() || n->isExternal() ||
          n->isIncomplete() || n->isUnknown() || n->isIntToPtr() ||
          n->isPtrToInt() || allocSites.empty() || !validExtra)
        return facts;

      // A common *lower* bound does not require a singleton. Account for
      // each site's base in the graph (negative GEPs may shift a node).
      // Never infer an exact size or non-nullness from a multi-site node.
      const __int128 totalOff = static_cast<__int128>(c.getOffset()) + extra;
      uint64_t minimum = UINT64_MAX;
      for (const Value *site : allocSites) {
        const auto siteOff = allocSites.size() == 1
                                 ? getSeaDsaObjectOrigin(F, *n)
                                 : getUniqueSiteOffsetInGraph(G, site, n);
        const auto size = getConstantAllocationSize(site, dl_, tli, specs_, awi);
        if (!siteOff || !size || totalOff < *siteOff ||
            totalOff - *siteOff > *size ||
            n->size() > static_cast<__int128>(*siteOff) + *size)
          return facts;
        minimum = std::min(minimum,
                           *size - static_cast<uint64_t>(totalOff - *siteOff));
      }
      facts.minRemainingBytes = minimum;
      if (allocSites.size() == 1) {
        facts.exactRemainingBytes = minimum;
        if (isa<AllocaInst>(*allocSites.begin()) && !isa<LoadInst>(stripped) &&
            !isa<PHINode>(stripped) && !isa<SelectInst>(stripped)) {
          facts.mayBeNull = false;
          facts.knownValidObject = minimum > 0;
        }
      }
    }
  }

  return facts;
}

std::vector<HeapRegionOracle::ScalarRegionCandidate>
HeapRegionOracle::collectFunctionScalarCandidates(
    const Function &F, std::size_t maxRegions) const {
  std::vector<ScalarRegionCandidate> candidates;
  if (F.isDeclaration() || F.empty() || maxRegions == 0)
    return candidates;

  struct TypeObs {
    ScalarRegionCandidate cand;
    bool inconsistent = false;
  };
  std::map<RegionKey, TypeObs> obsMap;

  auto recordNonScalarUse = [&](const Value *ptr, uint64_t accessBytes) {
    if (!ptr || !ptr->getType()->isPointerTy())
      return;
    ResolvedAccess ra = resolveAccess(F, nullptr, ptr, accessBytes, nullptr);
    if (ra.canStrongUpdate()) {
      auto it = obsMap.find(ra.targets.front());
      if (it != obsMap.end())
        it->second.inconsistent = true;
    }
  };

  auto considerPtr = [&](const Value *ptr, Type *valTy) {
    if (!ptr || !ptr->getType()->isPointerTy() || !valTy || !valTy->isSized())
      return;
    const TypeSize storeTs = dl_.getTypeStoreSize(valTy);
    if (storeTs.isScalable())
      return;
    const uint64_t bytes = storeTs.getFixedSize();
    if (bytes == 0)
      return;

    const bool isPtr = valTy->isPointerTy();
    const bool isInt =
        valTy->isIntegerTy() && valTy->getIntegerBitWidth() >= 1 &&
        valTy->getIntegerBitWidth() <= 64;

    ResolvedAccess ra = resolveAccess(F, nullptr, ptr, bytes, valTy);
    if (!ra.canStrongUpdate())
      return;
    const RegionKey &rk = ra.targets.front();
    auto it = obsMap.find(rk);
    if (!isPtr && !isInt) {
      if (it == obsMap.end()) {
        TypeObs bad;
        bad.inconsistent = true;
        obsMap.emplace(rk, bad);
      } else {
        it->second.inconsistent = true;
      }
      return;
    }

    const unsigned intBits = isInt ? valTy->getIntegerBitWidth() : 0;
    if (it == obsMap.end()) {
      TypeObs obs;
      obs.cand.key = rk;
      obs.cand.valueType = valTy;
      obs.cand.isPointer = isPtr;
      obs.cand.intBits = intBits;
      obsMap.emplace(rk, obs);
    } else if (!it->second.inconsistent) {
      if (it->second.cand.isPointer != isPtr ||
          (!isPtr && it->second.cand.intBits != intBits)) {
        it->second.inconsistent = true;
      }
    }
  };

  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      if (const auto *LI = dyn_cast<LoadInst>(&I)) {
        considerPtr(LI->getPointerOperand(), LI->getType());
      } else if (const auto *SI = dyn_cast<StoreInst>(&I)) {
        considerPtr(SI->getPointerOperand(),
                    SI->getValueOperand()->getType());
      } else if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
        if (RMW->getValOperand()->getType()->isSized()) {
          const TypeSize ts = dl_.getTypeStoreSize(RMW->getValOperand()->getType());
          if (!ts.isScalable())
            recordNonScalarUse(RMW->getPointerOperand(), ts.getFixedSize());
        }
      } else if (const auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
        if (CX->getNewValOperand()->getType()->isSized()) {
          const TypeSize ts =
              dl_.getTypeStoreSize(CX->getNewValOperand()->getType());
          if (!ts.isScalable())
            recordNonScalarUse(CX->getPointerOperand(), ts.getFixedSize());
        }
      }
    }
  }

  candidates.reserve(obsMap.size());
  for (const auto &kv : obsMap) {
    if (kv.second.inconsistent)
      continue;
    candidates.push_back(kv.second.cand);
  }

  if (candidates.size() > maxRegions) {
    std::stable_sort(candidates.begin(), candidates.end(),
                     [&](const ScalarRegionCandidate &a,
                         const ScalarRegionCandidate &b) {
                       const bool sa = isStrictlyLocalTo(a.key.regionId, F);
                       const bool sb = isStrictlyLocalTo(b.key.regionId, F);
                       if (sa != sb)
                         return sa > sb;
                       const bool ca = isStackConfinedTo(a.key.regionId, F);
                       const bool cb = isStackConfinedTo(b.key.regionId, F);
                       if (ca != cb)
                         return ca > cb;
                       return a.key < b.key;
                     });
    candidates.resize(maxRegions);
  }
  return candidates;
}

std::vector<RegionKey>
HeapRegionOracle::collectFunctionScalarRegions(const Function &F,
                                               std::size_t maxRegions) const {
  std::vector<RegionKey> regions;
  auto cands = collectFunctionScalarCandidates(F, maxRegions);
  regions.reserve(cands.size());
  for (const auto &c : cands)
    regions.push_back(c.key);
  return regions;
}

std::vector<HeapRegionOracle::EntryGlobalSlotInit>
HeapRegionOracle::collectEntryGlobalInitializers(
    const Function &entryFn, std::size_t maxSlots) const {
  std::vector<EntryGlobalSlotInit> out;
  if (hasGlobalCtors_ || entryFn.getName() != "main" || maxSlots == 0)
    return out;

  struct Obs {
    EntryGlobalSlotInit init;
    bool inconsistent = false;
  };
  std::map<RegionKey, Obs> obsMap;

  auto inspectGlobalAccess = [&](const Function &F, const Instruction &I,
                                 const Value *ptr, Type *valTy) {
    if (!ptr || !ptr->getType()->isPointerTy() || !valTy || !valTy->isSized())
      return;
    const TypeSize ts = dl_.getTypeStoreSize(valTy);
    if (ts.isScalable() || ts.getFixedSize() == 0)
      return;

    // A field may only be read through a formal or a reloaded pointer. Its
    // initial value belongs to the unique storage cell, not to the SSA name.
    const ResolvedAccess ra =
        resolveAccess(F, &I, ptr, ts.getFixedSize(), valTy);
    if (!ra.canStrongUpdate())
      return;
    const RegionKey &rk = ra.targets.front();
    const auto *meta = getRegionMeta(rk.regionId);
    const auto *GV = meta ? dyn_cast_or_null<GlobalVariable>(meta->canonicalAlloc)
                          : nullptr;
    if (!GV || GV->isDeclaration() || !GV->hasInitializer() ||
        GV->isConstant() || GV->isExternallyInitialized() ||
        GV->isInterposable() || GV->hasExternalWeakLinkage()) {
      return;
    }

    const bool isPtr = valTy->isPointerTy();
    const bool isInt =
        valTy->isIntegerTy() && valTy->getIntegerBitWidth() >= 1 &&
        valTy->getIntegerBitWidth() <= 64;
    if (!isPtr && !isInt)
      return;

    const unsigned intBits = isInt ? valTy->getIntegerBitWidth() : 0;

    auto it = obsMap.find(rk);
    if (it != obsMap.end()) {
      if (!it->second.inconsistent &&
          (it->second.init.isPointer != isPtr ||
           (!isPtr && it->second.init.intBits != intBits))) {
        it->second.inconsistent = true;
      }
      return;
    }

    auto initVal = lookupGlobalInitForRegion(rk, /*atProgramEntry=*/true, valTy);
    if (!initVal.has_value())
      return;

    Obs o;
    o.init.key = rk;
    o.init.value = *initVal;
    o.init.valueType = valTy;
    o.init.isPointer = isPtr;
    o.init.intBits = intBits;
    obsMap.emplace(rk, std::move(o));
  };

  for (const Function &F : module_) {
    if (F.isDeclaration() || F.empty())
      continue;
    for (const BasicBlock &BB : F) {
      for (const Instruction &I : BB) {
        if (const auto *LI = dyn_cast<LoadInst>(&I)) {
          inspectGlobalAccess(F, I, LI->getPointerOperand(), LI->getType());
        } else if (const auto *SI = dyn_cast<StoreInst>(&I)) {
          inspectGlobalAccess(F, I, SI->getPointerOperand(),
                              SI->getValueOperand()->getType());
        }
      }
    }
  }

  for (const auto &kv : obsMap) {
    if (kv.second.inconsistent)
      continue;
    out.push_back(kv.second.init);
    if (out.size() >= maxSlots)
      break;
  }
  return out;
}

std::shared_ptr<lotus::AliasAnalysisWrapper>
createVerificationAliasAnalysis(Module &M, StringRef variant) {
  StringRef v = variant.trim();
  if (v.equals_insensitive("off") || v.equals_insensitive("none") ||
      v.equals_insensitive("false")) {
    return nullptr;
  }

  if (!M.isMaterialized()) {
    if (Error err = M.materializeAll()) {
      consumeError(std::move(err));
      return nullptr;
    }
  }

  auto tryCreate = [&](const lotus::AAConfig &cfg)
      -> std::shared_ptr<lotus::AliasAnalysisWrapper> {
    try {
      auto aa = lotus::AliasAnalysisFactory::create(M, cfg);
      if (aa && aa->isInitialized())
        return std::shared_ptr<lotus::AliasAnalysisWrapper>(std::move(aa));
    } catch (...) {
    }
    return nullptr;
  };

  if (v.empty() || v.equals_insensitive("seadsa") ||
      v.equals_insensitive("seadsa-cs")) {
    if (auto aa = tryCreate(lotus::AAConfig::SeaDsa()))
      return aa;
    return tryCreate(lotus::AAConfig::SeaDsa_CI());
  }
  if (v.equals_insensitive("seadsa-ci")) {
    return tryCreate(lotus::AAConfig::SeaDsa_CI());
  }
  if (v.equals_insensitive("sparrow") || v.equals_insensitive("andersen") ||
      v.equals_insensitive("sparrow-aa") || v.equals_insensitive("sparrowaa") ||
      v.equals_insensitive("sparrow-ci") ||
      v.equals_insensitive("andersen-noctx") ||
      v.equals_insensitive("andersen-0cfa")) {
    if (auto aa = tryCreate(lotus::AAConfig::SparrowAA_NoCtx()))
      return aa;
    return tryCreate(lotus::AAConfig::SeaDsa_CI());
  }
  if (v.equals_insensitive("sparrow-1cfa") ||
      v.equals_insensitive("sparrow-aa-1cfa") ||
      v.equals_insensitive("sparrowaa-1cfa") ||
      v.equals_insensitive("andersen-1cfa")) {
    if (auto aa = tryCreate(lotus::AAConfig::SparrowAA_1CFA()))
      return aa;
    return tryCreate(lotus::AAConfig::SeaDsa_CI());
  }
  if (v.equals_insensitive("sparrow-2cfa") ||
      v.equals_insensitive("sparrow-aa-2cfa") ||
      v.equals_insensitive("sparrowaa-2cfa") ||
      v.equals_insensitive("andersen-2cfa")) {
    if (auto aa = tryCreate(lotus::AAConfig::SparrowAA_2CFA()))
      return aa;
    return tryCreate(lotus::AAConfig::SeaDsa_CI());
  }
  if (v.equals_insensitive("dyck") || v.equals_insensitive("dyckaa")) {
    if (auto aa = tryCreate(lotus::AAConfig::DyckAA()))
      return aa;
    return tryCreate(lotus::AAConfig::SeaDsa_CI());
  }
  if (auto aa = tryCreate(lotus::AAConfig::SeaDsa()))
    return aa;
  return tryCreate(lotus::AAConfig::SeaDsa_CI());
}

void HeapRegionOracle::prepareGlobalScalars(const Function &entry) {
  // This is called once, before dispatching the native analysis. Bounds of
  // local formals also depend on the selected entry and its call closure.
  pointerFactsCache_.clear();
  singletonScalars_.reset();
  globalScalars_.clear();
  invariantLoads_.clear();
  scalarFunctions_.clear();
  if (entry.getName() != "main" || !module_.isMaterialized() ||
      hasGlobalCtors_ || !module_.getModuleInlineAsm().empty())
    return;

  // Build the inverse of the entry's call graph. Propagating uses up this
  // graph also handles recursive SCCs. A call with unknown effects must not
  // be treated like an unrelated store: it can access exported symbols or
  // call back into code that writes a private global.
  using Functions = std::unordered_set<const Function *>;
  std::unordered_map<const Function *, Functions> callers;
  Functions opaque;
  auto &reachable = scalarFunctions_;
  reachable.insert(&entry);
  SmallVector<const Function *, 32> work{&entry};
  while (!work.empty()) {
    const Function *fn = work.pop_back_val();
    for (const Instruction &I : instructions(*fn)) {
      const auto *cb = dyn_cast<CallBase>(&I);
      // A memcpy/memset destination pointing into the global is rejected by
      // the use walk below, just like any other escaping address.
      if (!cb || isa<MemIntrinsic>(cb) || isLifetimeOrDbgIntrinsic(cb))
        continue;
      const auto targets = resolveCallTargets(*cb);
      if (cb->isInlineAsm() || !targets.isClosed || targets.targets.empty()) {
        opaque.insert(fn);
        continue;
      }
      for (const Function *callee : targets.targets) {
        if (callee->isDeclaration()) {
          if (cb->doesNotAccessMemory())
            continue;
          const auto effect = resolveModRef(*cb);
          if (effect.modifiesUnknownMemory || effect.modifiesEscapedOrGlobals ||
              effect.updatesOptind || !effect.modifiedRegions.empty())
            opaque.insert(fn);
          continue;
        }
        callers[callee].insert(fn);
        if (reachable.insert(callee).second)
          work.push_back(callee);
      }
    }
  }
  auto propagate = [&](Functions &functions) {
    work.append(functions.begin(), functions.end());
    while (!work.empty()) {
      const Function *fn = work.pop_back_val();
      for (const Function *caller : callers[fn])
        if (functions.insert(caller).second)
          work.push_back(caller);
    }
  };
  propagate(opaque);

  // CLAM-style singleton regions. Require both a unique, non-overlapping
  // cell and a closed use list. A unique allocation *site* alone does not
  // rule out aliases. Keep the ordinary memory model for escaped addresses,
  // type punning, variable indices and atomic/volatile accesses.
  struct Slot {
    Type *type = nullptr;
    GlobalScalar effects;
    SmallVector<const LoadInst *, 4> loads;
  };
  for (const GlobalVariable &gv : module_.globals()) {
    if (gv.isDeclaration() || gv.isConstant() || gv.isThreadLocal() ||
        gv.isExternallyInitialized() || gv.isInterposable() ||
        gv.hasExternalWeakLinkage() || gv.getAddressSpace() != 0 ||
        (!gv.hasLocalLinkage() && !opaque.empty()) ||
        !(gv.getValueType()->isIntegerTy() || gv.getValueType()->isStructTy()))
      continue;
    std::map<RegionKey, Slot> slots;
    auto collect = [&]() {
      SmallVector<const Value *, 8> pointers{&gv};
      while (!pointers.empty()) {
        const Value *ptr = pointers.pop_back_val();
        for (const User *user : ptr->users()) {
          if (const auto *gep = dyn_cast<GEPOperator>(user)) {
            if (!gep->hasAllConstantIndices())
              return false;
            pointers.push_back(user);
            continue;
          }
          const auto *load = dyn_cast<LoadInst>(user);
          const auto *store = dyn_cast<StoreInst>(user);
          if (!(load && load->isSimple()) &&
              !(store && store->isSimple() && store->getPointerOperand() == ptr))
            return false;
          const auto *inst = cast<Instruction>(user);
          Type *ty = load ? load->getType() : store->getValueOperand()->getType();
          if (!ty->isIntegerTy() || ty->getIntegerBitWidth() > 64)
            return false;
          const Function *fn = inst->getFunction();
          if (!reachable.count(fn))
            continue;
          const auto bytes = dl_.getTypeStoreSize(ty).getFixedSize();
          const auto access = resolveAccess(*fn, inst, ptr, bytes, ty);
          if (!access.canStrongUpdate())
            return false;
          const RegionKey &key = access.targets.front();
          const auto *meta = getRegionMeta(key.regionId);
          if (!meta || meta->canonicalAlloc != &gv)
            return false;
          auto &slot = slots[key];
          if (slot.type && slot.type != ty)
            return false;
          slot.type = ty;
          if (load) {
            slot.effects.readers.insert(fn);
            slot.loads.push_back(load);
          } else {
            slot.effects.writers.insert(fn);
          }
        }
      }
      return true;
    };
    if (!collect())
      continue;
    // A constant GEP can still overlap a differently sized field. Reject
    // such layouts even when the AA backend doesn't report type overlaps.
    bool overlaps = false;
    for (auto it = slots.begin(); it != slots.end(); ++it) {
      auto next = std::next(it);
      if (next != slots.end() && it->first.overlaps(next->first)) {
        overlaps = true;
        break;
      }
    }
    if (overlaps)
      continue;
    for (auto &[key, slot] : slots) {
      if (slot.loads.empty())
        continue;
      auto &effects = slot.effects;
      effects.writers.insert(opaque.begin(), opaque.end());
      propagate(effects.readers);
      propagate(effects.writers);
      if (effects.writers.empty()) {
        if (auto init = lookupEntryGlobalValue(&gv, key.offset, key.size,
                                               slot.type))
          for (const LoadInst *load : slot.loads)
            invariantLoads_.emplace(load, init->intVal);
      }
      globalScalars_.emplace(key, std::move(effects));
    }
  }
}

HeapRegionOracle::ScalarEffect
HeapRegionOracle::scalarEffect(const Function &callee, const RegionKey &key) const {
  auto it = globalScalars_.find(key);
  if (it == globalScalars_.end() || !scalarFunctions_.count(&callee))
    return ScalarEffect::Untracked;
  if (it->second.writers.count(&callee))
    return ScalarEffect::Modified;
  return it->second.readers.count(&callee) ? ScalarEffect::ReadOnly
                                          : ScalarEffect::Unused;
}

const APInt *HeapRegionOracle::invariantGlobalLoad(const LoadInst &load) const {
  auto it = invariantLoads_.find(&load);
  return it == invariantLoads_.end() ? nullptr : &it->second;
}

uint32_t HeapRegionOracle::canonicalizeRegionId(uint32_t regionId) const {
  if (regionId == 0)
    return 0;
  std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
  auto it = regionMeta_.find(regionId);
  if (it != regionMeta_.end() && it->second.isRecentInstance &&
      it->second.pairedSummaryRegionId != 0)
    return it->second.pairedSummaryRegionId;
  return regionId;
}

void HeapRegionOracle::computeTransitiveFootprintsLocked() const {
  if (footprintsComputed_)
    return;
  footprintsComputed_ = true;
  unknownFootprint_.readsUnknownMemory = true;
  unknownFootprint_.modifiesUnknownMemory = true;

  std::unordered_map<const Function *, std::vector<FootprintEdge>> callersOf;
  std::vector<const Function *> definedFns;

  for (const Function &F : module_) {
    if (F.isDeclaration() || F.empty())
      continue;
    definedFns.push_back(&F);
    FunctionMemoryFootprint fp;
    fp.readsUnknownMemory = false;
    fp.modifiesUnknownMemory = false;
    auto recordKey = [&](RegionKey key, bool read, bool write) {
      key.regionId = canonicalizeRegionId(key.regionId);
      if (read)
        addSpan(fp.readRegions, fp.readFields, fp.readsUnknownMemory, key);
      if (write)
        addSpan(fp.modifiedRegions, fp.modifiedFields, fp.modifiesUnknownMemory,
                key);
    };

    auto recordAccess = [&](const Instruction *ctx, const Value *ptr,
                            uint64_t bytes, bool isRead, bool isWrite) {
      if (!ptr || !ptr->getType()->isPointerTy())
        return;
      const ResolvedAccess ra = resolveAccess(F, ctx, ptr, bytes);
      if (ra.kind == AccessResolutionKind::ExactTargets) {
        for (const RegionKey &rk : ra.targets)
          recordKey(rk, isRead, isWrite);
      } else if (ra.kind == AccessResolutionKind::Unknown) {
        recordKey({}, isRead, isWrite);
      }
    };

    std::unordered_set<const Function *> sharedEdges;
    auto addEdge = [&](const CallBase &cb, const Function &callee) {
      if ((!seadsa_ || seadsa_->kind() ==
                           seadsa::GlobalAnalysisKind::CONTEXT_INSENSITIVE) &&
          !sharedEdges.insert(&callee).second)
        return;
      callersOf[&callee].emplace_back(*this, cb, callee);
    };
    for (const BasicBlock &BB : F) {
      for (const Instruction &I : BB) {
        if (const auto *LI = dyn_cast<LoadInst>(&I)) {
          const auto ts = dl_.getTypeStoreSize(LI->getType());
          recordAccess(&I, LI->getPointerOperand(),
                       ts.isScalable() ? 0 : ts.getFixedSize(), true, false);
        } else if (const auto *SI = dyn_cast<StoreInst>(&I)) {
          const auto ts =
              dl_.getTypeStoreSize(SI->getValueOperand()->getType());
          recordAccess(&I, SI->getPointerOperand(),
                       ts.isScalable() ? 0 : ts.getFixedSize(), false, true);
        } else if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
          const auto ts = dl_.getTypeStoreSize(RMW->getValOperand()->getType());
          recordAccess(&I, RMW->getPointerOperand(),
                       ts.isScalable() ? 0 : ts.getFixedSize(), true, true);
        } else if (const auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
          const auto ts =
              dl_.getTypeStoreSize(CX->getNewValOperand()->getType());
          recordAccess(&I, CX->getPointerOperand(),
                       ts.isScalable() ? 0 : ts.getFixedSize(), true, true);
        } else if (const auto *mem = dyn_cast<MemIntrinsic>(&I)) {
          const auto bytes = memoryLength(*mem);
          if (bytes == 0)
            continue;
          recordAccess(&I, mem->getRawDest(), bytes.value_or(0), false, true);
          if (const auto *copy = dyn_cast<MemTransferInst>(mem))
            recordAccess(&I, copy->getRawSource(), bytes.value_or(0), true, false);
        } else if (const auto *CB = dyn_cast<CallBase>(&I)) {
          if (CB->getIntrinsicID() == Intrinsic::lifetime_start ||
              CB->getIntrinsicID() == Intrinsic::lifetime_end) {
            // Both markers reset initialization of the referenced storage.
            recordAccess(CB, CB->getArgOperand(1), 0, false, true);
            continue;
          }
          if (isLifetimeOrDbgIntrinsic(CB) || CB->doesNotAccessMemory())
            continue;
          if (CB->isInlineAsm()) {
            recordKey({}, true, true);
            continue;
          }
          const Value *calledOp =
              CB->getCalledOperand()
                  ? CB->getCalledOperand()->stripPointerCasts()
                  : nullptr;
          const Function *directCallee = dyn_cast_or_null<Function>(calledOp);
          if (directCallee && !directCallee->isDeclaration() &&
              !directCallee->empty()) {
            addEdge(*CB, *directCallee);
            continue;
          }
          const ResolvedCallTargets rct = resolveCallTargets(*CB);
          bool allDefined = rct.isClosed && !rct.targets.empty();
          if (allDefined) {
            for (const Function *t : rct.targets) {
              if (!t || t->isDeclaration() || t->empty()) {
                allDefined = false;
                break;
              }
            }
          }
          if (allDefined) {
            for (const Function *t : rct.targets)
              addEdge(*CB, *t);
            continue;
          }
          const CallModRefEffect eff = resolveModRef(*CB);
          if (eff.modifiesUnknownMemory) {
            recordKey({}, true, true);
          } else {
            for (const RegionKey &mk : eff.modifiedRegions)
              recordKey(mk, false, true);
            if (eff.returnsFreshAllocation) {
              if (auto allocId = getCanonicalAllocationRegionId(F, *CB)) {
                recordKey({*allocId, -1, 0, true}, false, true);
              }
              recordAccess(CB, CB, 0, false, true);
            }
            if (eff.updatesOptind && eff.optindRegion) {
              recordKey(*eff.optindRegion, true, true);
            }
            if (!eff.returnsFreshAllocation) {
              if (eff.modifiesEscapedOrGlobals) {
                recordKey({}, true, false);
              } else {
                for (const Value *arg : CB->args()) {
                  if (arg && arg->getType()->isPointerTy())
                    recordAccess(CB, arg, 0, true, false);
                }
              }
            }
          }
        }
      }
    }

    transitiveFootprints_.emplace(&F, std::move(fp));
  }

  // Worklist fixpoint propagation: merge callee footprints into callers.
  std::deque<const Function *> wl;
  std::unordered_set<const Function *> inWl;
  for (const Function *F : definedFns) {
    wl.push_back(F);
    inWl.insert(F);
  }
  while (!wl.empty()) {
    const Function *callee = wl.front();
    wl.pop_front();
    inWl.erase(callee);
    auto cIt = callersOf.find(callee);
    if (cIt == callersOf.end())
      continue;
    const FunctionMemoryFootprint &src = transitiveFootprints_.at(callee);
    for (const auto &edge : cIt->second) {
      auto &dst = transitiveFootprints_.at(edge.caller);
      if (&dst == &src && edge.identity)
        continue;
      auto merge = [&](const Ids &ids, const Fields &fields, bool unknown,
                       Ids &outIds, Fields &outFields, bool &outUnknown) {
        if (outUnknown)
          return false;
        if (unknown || !edge.complete)
          return addSpan(outIds, outFields, outUnknown, {});
        // Stage the translations: a recursive call can write into the same
        // map as its input (including widening a span to a whole object).
        SmallVector<RegionKey, 16> updates;
        for (uint32_t id : ids) {
          if (isLocalAllocaOf(id, *callee))
            continue;
          auto it = fields.find(id);
          if (it == fields.end()) {
            updates.push_back(edge.translate({id, -1, 0, true}).value_or(RegionKey{}));
          } else {
            for (const RegionKey &key : it->second)
              updates.push_back(edge.translate(key).value_or(RegionKey{}));
          }
        }
        bool changed = false;
        for (const auto &key : updates)
          changed |= addSpan(outIds, outFields, outUnknown, key);
        return changed;
      };
      bool changed = merge(src.readRegions, src.readFields, src.readsUnknownMemory,
                           dst.readRegions, dst.readFields, dst.readsUnknownMemory);
      changed |= merge(src.modifiedRegions, src.modifiedFields,
                       src.modifiesUnknownMemory, dst.modifiedRegions,
                       dst.modifiedFields, dst.modifiesUnknownMemory);
      if (changed && inWl.insert(edge.caller).second)
        wl.push_back(edge.caller);
    }
  }
}

const FunctionMemoryFootprint &
HeapRegionOracle::getTransitiveFunctionFootprint(const Function &F) const {
  std::lock_guard<std::recursive_mutex> lk(cacheMutex_);
  if (!footprintsComputed_)
    computeTransitiveFootprintsLocked();
  auto it = transitiveFootprints_.find(&F);
  if (it == transitiveFootprints_.end())
    return unknownFootprint_;
  return it->second;
}

} // namespace symabs_ai
