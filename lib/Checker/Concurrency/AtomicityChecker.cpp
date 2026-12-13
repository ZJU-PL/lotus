//===----------------------------------------------------------------------===//
// AtomicityChecker.cpp – detect atomicity violations
// Implements two complementary passes:
//
//  1. CFG/dominance-validated critical section discovery and comparison of
//     conflicting parallel critical sections under disjoint locks.
//  2. Classic 3-access unserializable interleaving detection (R-W-R, R-W-W,
//     W-W-R, W-R-W, W-W-W) across:
//       - split critical sections (lock; A1; unlock; ...; lock; A2; unlock;),
//       - mixed-lock or atomic check-then-act sequences, and
//       - unprotected check-then-act / read-modify-write sequences with local
//         data or control dependence between A1 and A2.
//
//  Author: rainoftime
//===----------------------------------------------------------------------===//

#include "Checker/Concurrency/AtomicityChecker.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Concurrency/Core/ConcurrencyContext.h"
#include "Concurrency/MHP/HappensBeforeAnalysis.h"
#include "Concurrency/Thread/Sharing/EscapeAnalysis.h"
#include "Concurrency/Thread/Sharing/StaticThreadSharingAnalysis.h"
#include "Concurrency/Thread/Sharing/ThreadLocalAnalysis.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/PostDominators.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using namespace mhp;

namespace concurrency {

namespace {

std::string formatLoc(const Instruction &I) {
  if (const DebugLoc &DL = I.getDebugLoc()) {
    return (Twine(DL->getFilename()) + ":" + Twine(DL->getLine())).str();
  }
  std::string S;
  raw_string_ostream OS(S);
  OS << I.getFunction()->getName() << ':' << I.getParent()->getName();
  return OS.str();
}

struct AtomicityAccessOperand {
  const Value *ptr = nullptr;
  bool isWrite = false;
  uint64_t sizeBytes = 0; // 0 = unknown
};

bool isLibcMemOp(const CallBase *cb, bool &isTransfer) {
  isTransfer = false;
  if (!cb || isa<MemIntrinsic>(cb))
    return false;
  const Function *callee = cb->getCalledFunction();
  if (!callee || !callee->isDeclaration())
    return false;
  StringRef name = callee->getName();
  if (name == "memcpy" || name == "memmove" || name == "__memcpy_chk" ||
      name == "__memmove_chk") {
    if (cb->arg_size() >= 3 && cb->getArgOperand(0)->getType()->isPointerTy() &&
        cb->getArgOperand(1)->getType()->isPointerTy()) {
      isTransfer = true;
      return true;
    }
  } else if (name == "memset" || name == "__memset_chk") {
    if (cb->arg_size() >= 3 && cb->getArgOperand(0)->getType()->isPointerTy()) {
      isTransfer = false;
      return true;
    }
  }
  return false;
}

bool isStaticSharingSupportedInst(const Instruction *inst) {
  return isa<LoadInst>(inst) || isa<StoreInst>(inst) ||
         isa<AtomicRMWInst>(inst) || isa<AtomicCmpXchgInst>(inst) ||
         isa<MemIntrinsic>(inst);
}

uint64_t getTypeSizeOrZero(const Type *ty, const DataLayout &DL) {
  if (!ty || !ty->isSized())
    return 0;
  return DL.getTypeStoreSize(const_cast<Type *>(ty));
}

SmallVector<AtomicityAccessOperand, 2>
getAtomicityAccessOperands(const Instruction *inst, const DataLayout &DL) {
  SmallVector<AtomicityAccessOperand, 2> ops;
  if (!inst)
    return ops;
  if (const auto *L = dyn_cast<LoadInst>(inst)) {
    ops.push_back(
        {L->getPointerOperand(), false, getTypeSizeOrZero(L->getType(), DL)});
  } else if (const auto *S = dyn_cast<StoreInst>(inst)) {
    ops.push_back({S->getPointerOperand(), true,
                   getTypeSizeOrZero(S->getValueOperand()->getType(), DL)});
  } else if (const auto *RMW = dyn_cast<AtomicRMWInst>(inst)) {
    ops.push_back({RMW->getPointerOperand(), true,
                   getTypeSizeOrZero(RMW->getValOperand()->getType(), DL)});
  } else if (const auto *CAS = dyn_cast<AtomicCmpXchgInst>(inst)) {
    ops.push_back({CAS->getPointerOperand(), true,
                   getTypeSizeOrZero(CAS->getCompareOperand()->getType(), DL)});
  } else if (const auto *MS = dyn_cast<MemSetInst>(inst)) {
    uint64_t len = 0;
    if (const auto *CI = dyn_cast_or_null<ConstantInt>(MS->getLength()))
      len = CI->getZExtValue();
    ops.push_back({MS->getRawDest(), true, len});
  } else if (const auto *MT = dyn_cast<MemTransferInst>(inst)) {
    uint64_t len = 0;
    if (const auto *CI = dyn_cast_or_null<ConstantInt>(MT->getLength()))
      len = CI->getZExtValue();
    ops.push_back({MT->getRawDest(), true, len});
    ops.push_back({MT->getRawSource(), false, len});
  } else if (const auto *CB = dyn_cast<CallBase>(inst)) {
    bool isTransfer = false;
    if (isLibcMemOp(CB, isTransfer)) {
      uint64_t len = 0;
      if (const auto *CI = dyn_cast_or_null<ConstantInt>(CB->getArgOperand(2)))
        len = CI->getZExtValue();
      ops.push_back({CB->getArgOperand(0), true, len});
      if (isTransfer)
        ops.push_back({CB->getArgOperand(1), false, len});
    }
  }
  return ops;
}

bool isAtomicInst(const Instruction &I) {
  if (isa<AtomicRMWInst>(&I) || isa<AtomicCmpXchgInst>(&I))
    return true;
  if (const auto *L = dyn_cast<LoadInst>(&I))
    return L->isAtomic();
  if (const auto *S = dyn_cast<StoreInst>(&I))
    return S->isAtomic();
  return false;
}

bool isIgnorableStructType(const StructType *st) {
  if (!st || !st->hasName())
    return false;
  StringRef name = st->getName();
  if (name.startswith("struct."))
    name = name.drop_front(7);
  else if (name.startswith("class."))
    name = name.drop_front(6);
  else if (name.startswith("union."))
    name = name.drop_front(6);
  if (name.startswith("std::__1::"))
    name = name.drop_front(10);
  else if (name.startswith("std::"))
    name = name.drop_front(5);
  if (size_t dot = name.find('.'); dot != StringRef::npos) {
    StringRef suffix = name.substr(dot + 1);
    bool allDigits = !suffix.empty() &&
                     std::all_of(suffix.begin(), suffix.end(),
                                 [](char c) { return c >= '0' && c <= '9'; });
    if (allDigits)
      name = name.substr(0, dot);
  }
  static const char *kIgnorable[] = {
      "pthread_mutex_t", "pthread_cond_t", "pthread_barrier_t",
      "pthread_rwlock_t", "pthread_spinlock_t", "pthread_once_t",
      "__pthread_mutex_s", "__pthread_cond_s", "mutex", "recursive_mutex",
      "shared_mutex", "timed_mutex", "condition_variable", "once_flag",
      "spinlock_t", "FILE", "__FILE", "_IO_FILE", "__jmp_buf_tag"};
  for (const char *ig : kIgnorable) {
    if (name.equals(ig))
      return true;
  }
  return false;
}

bool isIgnorableAccess(const Instruction *inst, const Value *loc) {
  if (!loc)
    return true;
  auto checkType = [](const Type *ty) {
    const auto *st = dyn_cast_or_null<StructType>(ty);
    return st && isIgnorableStructType(st);
  };
  if (const auto *L = dyn_cast_or_null<LoadInst>(inst)) {
    if (checkType(L->getType()))
      return true;
  } else if (const auto *S = dyn_cast_or_null<StoreInst>(inst)) {
    if (checkType(S->getValueOperand()->getType()))
      return true;
  }
  const Value *stripped = loc->stripPointerCasts();
  if (const auto *gep = dyn_cast<GEPOperator>(stripped)) {
    if (checkType(gep->getResultElementType()) ||
        checkType(gep->getSourceElementType()))
      return true;
  }
  const Value *base = getUnderlyingObject(stripped);
  if (const auto *gv = dyn_cast_or_null<GlobalVariable>(base)) {
    if (gv->isThreadLocal() || gv->isConstant() ||
        checkType(gv->getValueType()))
      return true;
  } else if (const auto *ai = dyn_cast_or_null<AllocaInst>(base)) {
    if (checkType(ai->getAllocatedType()))
      return true;
  }
  return false;
}

bool areDisjointConstantOffsetLocations(const Value *p1, uint64_t s1,
                                        const Value *p2, uint64_t s2,
                                        const DataLayout &DL) {
  if (!p1 || !p2)
    return false;
  int64_t off1 = 0, off2 = 0;
  const Value *b1 = GetPointerBaseWithConstantOffset(p1, off1, DL);
  const Value *b2 = GetPointerBaseWithConstantOffset(p2, off2, DL);
  if (!b1 || !b2)
    return false;
  b1 = b1->stripPointerCasts();
  b2 = b2->stripPointerCasts();
  if (b1 != b2) {
    const bool b1Distinct = isa<GlobalVariable>(b1) || isa<AllocaInst>(b1);
    const bool b2Distinct = isa<GlobalVariable>(b2) || isa<AllocaInst>(b2);
    return b1Distinct && b2Distinct;
  }
  if (s1 == 0 || s2 == 0)
    return false;
  constexpr int64_t kMaxI64 = std::numeric_limits<int64_t>::max();
  if (s1 > static_cast<uint64_t>(kMaxI64) ||
      s2 > static_cast<uint64_t>(kMaxI64))
    return false;
  const int64_t sz1 = static_cast<int64_t>(s1);
  const int64_t sz2 = static_cast<int64_t>(s2);
  if ((off1 > 0 && off1 > kMaxI64 - sz1) ||
      (off2 > 0 && off2 > kMaxI64 - sz2))
    return false;
  const int64_t end1 = off1 + sz1;
  const int64_t end2 = off2 + sz2;
  return end1 <= off2 || end2 <= off1;
}

// Per-function cached CFG reachability using compact bitvectors computed lazily
// per source basic block so repeated reachability queries run in O(1).
struct FunctionReachability {
  DenseMap<const BasicBlock *, unsigned> bbToIdx;
  std::vector<const BasicBlock *> idxToBB;
  DenseMap<const Instruction *, unsigned> instOrdinal;
  std::vector<BitVector> reachCache;
  std::vector<bool> reachComputed;

  explicit FunctionReachability(const Function &F) {
    idxToBB.reserve(F.size());
    for (const BasicBlock &BB : F) {
      unsigned id = static_cast<unsigned>(idxToBB.size());
      bbToIdx[&BB] = id;
      idxToBB.push_back(&BB);
      unsigned ord = 0;
      for (const Instruction &I : BB) {
        instOrdinal[&I] = ord++;
      }
    }
    reachCache.resize(idxToBB.size());
    reachComputed.assign(idxToBB.size(), false);
  }

  const BitVector &getReachableFrom(unsigned srcIdx) {
    if (reachComputed[srcIdx])
      return reachCache[srcIdx];
    const unsigned n = static_cast<unsigned>(idxToBB.size());
    BitVector &bits = reachCache[srcIdx];
    bits.resize(n, false);
    SmallVector<unsigned, 32> worklist;
    for (const BasicBlock *succ : successors(idxToBB[srcIdx])) {
      auto it = bbToIdx.find(succ);
      if (it != bbToIdx.end() && !bits.test(it->second)) {
        bits.set(it->second);
        worklist.push_back(it->second);
      }
    }
    while (!worklist.empty()) {
      unsigned cur = worklist.pop_back_val();
      for (const BasicBlock *succ : successors(idxToBB[cur])) {
        auto it = bbToIdx.find(succ);
        if (it != bbToIdx.end() && !bits.test(it->second)) {
          bits.set(it->second);
          worklist.push_back(it->second);
        }
      }
    }
    reachComputed[srcIdx] = true;
    return bits;
  }

  bool canReach(const Instruction *from, const Instruction *to) {
    if (!from || !to || from == to || from->getFunction() != to->getFunction())
      return false;
    const BasicBlock *fromBB = from->getParent();
    const BasicBlock *toBB = to->getParent();
    if (fromBB == toBB) {
      auto fIt = instOrdinal.find(from);
      auto tIt = instOrdinal.find(to);
      if (fIt != instOrdinal.end() && tIt != instOrdinal.end() &&
          fIt->second < tIt->second) {
        return true;
      }
    }
    auto fromIt = bbToIdx.find(fromBB);
    auto toIt = bbToIdx.find(toBB);
    if (fromIt == bbToIdx.end() || toIt == bbToIdx.end())
      return false;
    return getReachableFrom(fromIt->second).test(toIt->second);
  }
};

// Returns true if there exists a CFG path from `from` to `to` along which
// `commonLock` is not must-held (in exclusive mode if `requireExclusive`) at
// some intermediate instruction.
bool hasUnprotectedGapBetween(const Instruction *from, const Instruction *to,
                              LockID commonLock, const LockSetAnalysis *lsa,
                              FunctionReachability &reach,
                              bool requireExclusive = false) {
  if (!from || !to || !commonLock || !lsa)
    return true;
  auto holdsRequiredLock = [&](const Instruction *inst) -> bool {
    if (!requireExclusive)
      return lsa->mustHoldLock(inst, commonLock);
    LockSet mustWrite = lsa->getMustWriteLockSetAt(inst);
    for (LockID l : mustWrite) {
      if (lsa->locksMustMatch(l, commonLock))
        return true;
    }
    return false;
  };
  const BasicBlock *fromBB = from->getParent();
  const BasicBlock *toBB = to->getParent();

  if (fromBB == toBB) {
    bool foundToAfterFrom = false;
    for (const Instruction *cur = from->getNextNode(); cur;
         cur = cur->getNextNode()) {
      if (cur == to) {
        foundToAfterFrom = true;
        break;
      }
      if (!holdsRequiredLock(cur))
        return true;
    }
    if (foundToAfterFrom)
      return false;
  }

  for (const Instruction *cur = from->getNextNode(); cur;
       cur = cur->getNextNode()) {
    if (!holdsRequiredLock(cur))
      return true;
  }

  auto toIt = reach.bbToIdx.find(toBB);
  if (toIt == reach.bbToIdx.end())
    return true;
  const unsigned toIdx = toIt->second;

  SmallVector<const BasicBlock *, 32> worklist;
  DenseSet<const BasicBlock *> visited;
  for (const BasicBlock *succ : successors(fromBB)) {
    if (visited.insert(succ).second)
      worklist.push_back(succ);
  }
  while (!worklist.empty()) {
    const BasicBlock *bb = worklist.pop_back_val();
    if (bb == toBB) {
      for (const Instruction &I : *bb) {
        if (&I == to)
          break;
        if (!holdsRequiredLock(&I))
          return true;
      }
      continue;
    }
    auto bbIt = reach.bbToIdx.find(bb);
    if (bbIt == reach.bbToIdx.end())
      continue;
    // Skip blocks that cannot even reach `toBB`.
    if (!reach.getReachableFrom(bbIt->second).test(toIdx))
      continue;
    for (const Instruction &I : *bb) {
      if (!holdsRequiredLock(&I))
        return true;
    }
    for (const BasicBlock *succ : successors(bb)) {
      if (visited.insert(succ).second)
        worklist.push_back(succ);
    }
  }
  return false;
}

// Local check-then-act / read-modify-write dependence test between A1 and A2:
// returns true if A2 is data-dependent on A1 (including through a local
// unpromoted stack slot) or control-dependent on a branch derived from A1.
bool hasLocalDataOrControlDependence(const Instruction *A1,
                                     const Instruction *A2,
                                     const PostDominatorTree &PDT,
                                     FunctionReachability &reach) {
  if (!A1 || !A2 || A1 == A2 || A1->getType()->isVoidTy())
    return false;

  SmallVector<const Value *, 16> worklist;
  DenseSet<const Value *> visited;
  worklist.push_back(A1);
  visited.insert(A1);
  unsigned budget = 64;

  while (!worklist.empty() && budget-- > 0) {
    const Value *cur = worklist.pop_back_val();
    for (const User *u : cur->users()) {
      const auto *uInst = dyn_cast<Instruction>(u);
      if (!uInst || uInst->getFunction() != A1->getFunction())
        continue;
      if (uInst == A2)
        return true;

      // Control dependence: A1 feeds a conditional branch/switch that guards A2
      // (A2 does not post-dominate the branch block, and A2 is reachable).
      if (const auto *br = dyn_cast<BranchInst>(uInst)) {
        if (br->isConditional() && br->getCondition() == cur) {
          const BasicBlock *condBB = br->getParent();
          if (condBB != A2->getParent() &&
              !PDT.dominates(A2->getParent(), condBB) &&
              reach.canReach(br, A2)) {
            return true;
          }
        }
        continue;
      }
      if (const auto *sw = dyn_cast<SwitchInst>(uInst)) {
        if (sw->getCondition() == cur) {
          const BasicBlock *condBB = sw->getParent();
          if (condBB != A2->getParent() &&
              !PDT.dominates(A2->getParent(), condBB) &&
              reach.canReach(sw, A2)) {
            return true;
          }
        }
        continue;
      }

      // Handle -O0 stack temporary forwarding: store A1 -> %tmp; load %tmp -> A2.
      if (const auto *st = dyn_cast<StoreInst>(uInst)) {
        if (st->getValueOperand() == cur) {
          if (const auto *slot = dyn_cast<AllocaInst>(
                  st->getPointerOperand()->stripPointerCasts())) {
            for (const User *slotUser : slot->users()) {
              if (const auto *ld = dyn_cast<LoadInst>(slotUser)) {
                if (reach.canReach(st, ld) && reach.canReach(ld, A2) &&
                    visited.insert(ld).second) {
                  worklist.push_back(ld);
                }
              }
            }
          }
        }
        continue;
      }

      if (isa<CastInst>(uInst) || isa<BinaryOperator>(uInst) ||
          isa<UnaryOperator>(uInst) || isa<ICmpInst>(uInst) ||
          isa<FCmpInst>(uInst) || isa<SelectInst>(uInst) ||
          isa<PHINode>(uInst) || isa<GetElementPtrInst>(uInst)) {
        if (visited.insert(uInst).second)
          worklist.push_back(uInst);
      }
    }
  }
  return false;
}

// Returns true if two non-write reads A1 and A2 feed a common downstream
// instruction (classic R-W-R non-repeatable read, e.g. `x + x` or `x == x`).
bool haveCommonDownstreamConsumer(const Instruction *A1,
                                  const Instruction *A2) {
  if (!A1 || !A2 || A1 == A2 || A1->getType()->isVoidTy() ||
      A2->getType()->isVoidTy() || A1->getFunction() != A2->getFunction())
    return false;

  auto collectForwardUses = [](const Instruction *root,
                               DenseSet<const Instruction *> &out) {
    SmallVector<const Value *, 16> wl;
    wl.push_back(root);
    unsigned budget = 32;
    while (!wl.empty() && budget-- > 0) {
      const Value *cur = wl.pop_back_val();
      for (const User *u : cur->users()) {
        const auto *uInst = dyn_cast<Instruction>(u);
        if (!uInst || uInst->getFunction() != root->getFunction())
          continue;
        if (out.insert(uInst).second &&
            (isa<CastInst>(uInst) || isa<BinaryOperator>(uInst) ||
             isa<UnaryOperator>(uInst) || isa<ICmpInst>(uInst) ||
             isa<FCmpInst>(uInst) || isa<SelectInst>(uInst) ||
             isa<PHINode>(uInst) || isa<GetElementPtrInst>(uInst))) {
          wl.push_back(uInst);
        }
      }
    }
  };

  DenseSet<const Instruction *> uses1;
  collectForwardUses(A1, uses1);
  if (uses1.empty())
    return false;

  SmallVector<const Value *, 16> wl;
  DenseSet<const Instruction *> seen2;
  wl.push_back(A2);
  unsigned budget = 32;
  while (!wl.empty() && budget-- > 0) {
    const Value *cur = wl.pop_back_val();
    for (const User *u : cur->users()) {
      const auto *uInst = dyn_cast<Instruction>(u);
      if (!uInst || uInst->getFunction() != A2->getFunction())
        continue;
      if (uses1.count(uInst))
        return true;
      if (seen2.insert(uInst).second &&
          (isa<CastInst>(uInst) || isa<BinaryOperator>(uInst) ||
           isa<UnaryOperator>(uInst) || isa<ICmpInst>(uInst) ||
           isa<FCmpInst>(uInst) || isa<SelectInst>(uInst) ||
           isa<PHINode>(uInst) || isa<GetElementPtrInst>(uInst))) {
        wl.push_back(uInst);
      }
    }
  }
  return false;
}

} // namespace

AtomicityChecker::AtomicityChecker(Module &M, IMHPAnalysis *MHP,
                                   LockSetAnalysis *LSA, ThreadAPI *TAPI,
                                   lotus::AliasAnalysisWrapper *AA)
    : m_module(M), m_mhpAnalysis(MHP), m_locksetAnalysis(LSA),
      m_threadAPI(TAPI), m_aliasAnalysis(AA) {}

void AtomicityChecker::collectCriticalSections() {
  m_csPerFunc.clear();

  for (Function &F : m_module) {
    if (F.isDeclaration())
      continue;

    SmallVector<std::pair<const Instruction *, LockID>, 4> acquires;
    SmallVector<std::pair<const Instruction *, LockID>, 4> releases;
    for (Instruction &I : instructions(F)) {
      if (m_threadAPI->isTDAcquire(&I)) {
        LockID l = m_locksetAnalysis ? m_locksetAnalysis->getLockValue(&I)
                                     : m_threadAPI->getAnalysisLockIdentity(&I);
        if (l)
          acquires.push_back({&I, l->stripPointerCasts()});
      } else if (m_threadAPI->isTDRelease(&I)) {
        LockID l = m_locksetAnalysis ? m_locksetAnalysis->getLockValue(&I)
                                     : m_threadAPI->getAnalysisLockIdentity(&I);
        if (l)
          releases.push_back({&I, l->stripPointerCasts()});
      }
    }
    if (acquires.empty() || releases.empty())
      continue;

    std::unique_ptr<DominatorTree> ownedDT;
    std::unique_ptr<PostDominatorTree> ownedPDT;
    const DominatorTree *DT = nullptr;
    const PostDominatorTree *PDT = nullptr;
    if (m_context) {
      DT = &m_context->getDominatorTree(F);
      PDT = &m_context->getPostDominatorTree(F);
    } else {
      ownedDT = std::make_unique<DominatorTree>(F);
      ownedPDT = std::make_unique<PostDominatorTree>(F);
      DT = ownedDT.get();
      PDT = ownedPDT.get();
    }

    auto locksMatch = [&](LockID a, LockID b) -> bool {
      if (a == b)
        return true;
      return m_locksetAnalysis && m_locksetAnalysis->locksMustMatch(a, b);
    };

    for (const auto &[Acq, AcqLock] : acquires) {
      const Instruction *bestRel = nullptr;
      SmallVector<const Instruction *, 4> matchingRels;
      DenseSet<const Instruction *> matchingRelSet;
      for (const auto &[Rel, RelLock] : releases) {
        if (!locksMatch(AcqLock, RelLock))
          continue;
        if (!DT->dominates(Acq, Rel))
          continue;
        matchingRels.push_back(Rel);
        matchingRelSet.insert(Rel);
        if (PDT->dominates(Rel, Acq)) {
          if (!bestRel || DT->dominates(Rel, bestRel)) {
            bestRel = Rel;
          }
        }
      }
      if (matchingRels.empty())
        continue;

      if (bestRel) {
        CriticalSection CS{Acq, bestRel, {}};
        for (Instruction &J : instructions(F)) {
          if (&J == Acq || &J == bestRel || !isMemoryAccess(&J))
            continue;
          if (DT->dominates(Acq, &J) && PDT->dominates(bestRel, &J)) {
            CS.Body.push_back(&J);
          }
        }
        m_csPerFunc[&F].push_back(std::move(CS));
        continue;
      }

      // Fallback when a critical section has multiple/early-return unlock paths
      // (so no single unlock post-dominates the acquire): walk forward along
      // CFG edges from Acq and stop at matching releases of AcqLock.
      CriticalSection CS{Acq, matchingRels.front(), {}};
      DenseSet<const BasicBlock *> visitedBBs;
      DenseSet<const Instruction *> addedBody;
      SmallVector<const BasicBlock *, 16> worklist;

      bool stoppedInAcqBB = false;
      for (const Instruction *cur = Acq->getNextNode(); cur;
           cur = cur->getNextNode()) {
        if (matchingRelSet.count(cur)) {
          stoppedInAcqBB = true;
          break;
        }
        if (isMemoryAccess(cur) && addedBody.insert(cur).second) {
          CS.Body.push_back(cur);
        }
      }
      if (!stoppedInAcqBB) {
        for (const BasicBlock *succ : successors(Acq->getParent())) {
          if (visitedBBs.insert(succ).second)
            worklist.push_back(succ);
        }
      }
      while (!worklist.empty()) {
        const BasicBlock *bb = worklist.pop_back_val();
        bool stopped = false;
        for (const Instruction &J : *bb) {
          if (matchingRelSet.count(&J)) {
            stopped = true;
            break;
          }
          if (isMemoryAccess(&J) && addedBody.insert(&J).second) {
            CS.Body.push_back(&J);
          }
        }
        if (!stopped) {
          for (const BasicBlock *succ : successors(bb)) {
            if (visitedBBs.insert(succ).second)
              worklist.push_back(succ);
          }
        }
      }
      if (!CS.Body.empty()) {
        m_csPerFunc[&F].push_back(std::move(CS));
      }
    }
  }
}

bool AtomicityChecker::isMemoryAccess(const Instruction *inst) const {
  if (isa<LoadInst>(inst) || isa<StoreInst>(inst) ||
      isa<AtomicRMWInst>(inst) || isa<AtomicCmpXchgInst>(inst) ||
      isa<MemIntrinsic>(inst))
    return true;
  if (const auto *CB = dyn_cast_or_null<CallBase>(inst)) {
    bool isTransfer = false;
    return isLibcMemOp(CB, isTransfer);
  }
  return false;
}

const Value *
AtomicityChecker::getMemoryLocation(const Instruction *inst) const {
  if (!inst)
    return nullptr;
  if (const auto *L = dyn_cast<LoadInst>(inst))
    return L->getPointerOperand();
  if (const auto *S = dyn_cast<StoreInst>(inst))
    return S->getPointerOperand();
  if (const auto *RMW = dyn_cast<AtomicRMWInst>(inst))
    return RMW->getPointerOperand();
  if (const auto *CAS = dyn_cast<AtomicCmpXchgInst>(inst))
    return CAS->getPointerOperand();
  if (const auto *MI = dyn_cast<MemIntrinsic>(inst))
    return MI->getRawDest();
  if (const auto *CB = dyn_cast<CallBase>(inst)) {
    bool isTransfer = false;
    if (isLibcMemOp(CB, isTransfer))
      return CB->getArgOperand(0);
  }
  return nullptr;
}

bool AtomicityChecker::mayAlias(const Value *v1, const Value *v2) const {
  if (!v1 || !v2)
    return false;
  if (v1 == v2)
    return true;
  const Value *s1 = v1->stripPointerCasts();
  const Value *s2 = v2->stripPointerCasts();
  if (s1 == s2)
    return true;
  if (m_aliasAnalysis) {
    if (m_aliasAnalysis->mayAlias(s1, s2))
      return true;
    std::vector<const Value *> pts;
    if (s1->getType()->isPointerTy() &&
        m_aliasAnalysis->getPointsToSet(s1, pts)) {
      for (const Value *target : pts) {
        if (target == s2 || m_aliasAnalysis->mayAlias(target, s2))
          return true;
      }
    }
    pts.clear();
    if (s2->getType()->isPointerTy() &&
        m_aliasAnalysis->getPointsToSet(s2, pts)) {
      for (const Value *target : pts) {
        if (target == s1 || m_aliasAnalysis->mayAlias(target, s1))
          return true;
      }
    }
    return false;
  }
  return true;
}

std::vector<ConcurrencyBugReport> AtomicityChecker::checkAtomicityViolations() {
  collectCriticalSections();

  std::vector<ConcurrencyBugReport> Reports;
  if (!m_mhpAnalysis || m_mhpAnalysis->isSingleThreaded())
    return Reports;

  const DataLayout &DL = m_module.getDataLayout();

  auto isDefinitelyThreadLocal = [&](const Instruction *inst,
                                     const Value *loc) -> bool {
    if (!inst || !loc)
      return true;
    const bool isBulkMemOp =
        isa<MemIntrinsic>(inst) ||
        (isa<CallBase>(inst) && [&]() {
          bool isTransfer = false;
          return isLibcMemOp(cast<CallBase>(inst), isTransfer);
        }());
    if (!isBulkMemOp && isIgnorableAccess(inst, loc))
      return true;
    if (m_threadLocalAnalysis &&
        m_threadLocalAnalysis->accessesThreadLocalStorage(inst))
      return true;
    if (m_staticThreadSharingAnalysis && isStaticSharingSupportedInst(inst) &&
        m_staticThreadSharingAnalysis->classify(inst) ==
            lotus::StaticThreadSharingAnalysis::SharingClassification::
                DefinitelyThreadLocal)
      return true;
    if (m_escapeAnalysis && !m_escapeAnalysis->isEscaped(loc)) {
      SmallVector<const Value *, 4> objs;
      if (loc->getType()->isPointerTy()) {
        getUnderlyingObjects(loc->stripPointerCasts(), objs);
      }
      // Only unescaped stack allocations are guaranteed thread-local: external
      // calls (e.g. pthread_getspecific, shmat, getters) return pointers that
      // EscapeAnalysis does not seed and may alias shared state.
      bool allLocal = !objs.empty();
      for (const Value *obj : objs) {
        if (!isa_and_nonnull<AllocaInst>(obj) ||
            m_escapeAnalysis->isEscaped(obj)) {
          allLocal = false;
          break;
        }
      }
      if (allLocal)
        return true;
    }
    return false;
  };

  auto locationsMayOverlap = [&](const Value *p1, uint64_t s1, const Value *p2,
                                 uint64_t s2) -> bool {
    if (areDisjointConstantOffsetLocations(p1, s1, p2, s2, DL))
      return false;
    return mayAlias(p1, p2);
  };

  // Phase 1: Compare conflicting parallel critical sections protected by
  // different locks (without a common outer must-held lock).
  SmallVector<std::pair<const CriticalSection *, mhp::LockID>, 16> AllSections;
  DenseMap<const Instruction *,
           SmallVector<std::pair<const CriticalSection *, mhp::LockID>, 2>>
      instToCS;
  for (auto &FuncPair : m_csPerFunc) {
    for (const auto &CS : FuncPair.second) {
      LockID l = m_locksetAnalysis
                     ? m_locksetAnalysis->getLockValue(CS.Acquire)
                     : m_threadAPI->getAnalysisLockIdentity(CS.Acquire);
      AllSections.push_back({&CS, l});
      for (const Instruction *bodyInst : CS.Body) {
        instToCS[bodyInst].push_back({&CS, l});
      }
    }
  }

  DenseMap<const Function *, std::unique_ptr<PostDominatorTree>> postDomCache;
  auto getPostDomTree = [&](const Function *F) -> const PostDominatorTree & {
    if (m_context)
      return m_context->getPostDominatorTree(*F);
    auto &entry = postDomCache[F];
    if (!entry)
      entry = std::make_unique<PostDominatorTree>(const_cast<Function &>(*F));
    return *entry;
  };

  for (size_t i = 0; i < AllSections.size(); ++i) {
    const CriticalSection &CS1 = *AllSections[i].first;
    mhp::LockID Lock1 = AllSections[i].second;
    if (!Lock1)
      continue;

    for (size_t j = i + 1; j < AllSections.size(); ++j) {
      const CriticalSection &CS2 = *AllSections[j].first;
      mhp::LockID Lock2 = AllSections[j].second;
      if (!Lock2)
        continue;

      // Skip same-lock critical sections only when at least one side acquires
      // the lock exclusively (two shared read-lock critical sections on the
      // same rwlock can execute concurrently).
      const bool cs1SharedOnly =
          m_threadAPI && m_threadAPI->isReadLockAcquire(CS1.Acquire) &&
          !m_threadAPI->isWriteLockAcquire(CS1.Acquire);
      const bool cs2SharedOnly =
          m_threadAPI && m_threadAPI->isReadLockAcquire(CS2.Acquire) &&
          !m_threadAPI->isWriteLockAcquire(CS2.Acquire);
      if ((!cs1SharedOnly || !cs2SharedOnly) &&
          (Lock1->stripPointerCasts() == Lock2->stripPointerCasts() ||
           (m_locksetAnalysis &&
            m_locksetAnalysis->locksMustMatch(Lock1, Lock2))))
        continue;

      if (!m_mhpAnalysis->mayHappenInParallel(CS1.Acquire, CS2.Acquire))
        continue;
      if (m_happensBeforeAnalysis &&
          (m_happensBeforeAnalysis->happensBefore(CS1.Acquire, CS2.Acquire) ||
           m_happensBeforeAnalysis->happensBefore(CS2.Acquire, CS1.Acquire)))
        continue;

      for (const Instruction *I1 : CS1.Body) {
        const auto ops1 = getAtomicityAccessOperands(I1, DL);
        for (const Instruction *I2 : CS2.Body) {
          const auto ops2 = getAtomicityAccessOperands(I2, DL);
          bool reportedPair = false;
          for (const auto &op1 : ops1) {
            if (isDefinitelyThreadLocal(I1, op1.ptr))
              continue;
            for (const auto &op2 : ops2) {
              if (!(op1.isWrite || op2.isWrite))
                continue;
              if (isDefinitelyThreadLocal(I2, op2.ptr))
                continue;
              if (m_locksetAnalysis &&
                  m_locksetAnalysis->mustMutuallyExclude(
                      I1,
                      op1.isWrite ? mhp::MemoryAccessKind::Write
                                  : mhp::MemoryAccessKind::Read,
                      I2,
                      op2.isWrite ? mhp::MemoryAccessKind::Write
                                  : mhp::MemoryAccessKind::Read))
                continue;
              if (!locationsMayOverlap(op1.ptr, op1.sizeBytes, op2.ptr,
                                       op2.sizeBytes))
                continue;

              std::string Desc =
                  "Potential atomicity violation between disjoint critical "
                  "sections at " +
                  formatLoc(*I1) + " and " + formatLoc(*I2);

              ConcurrencyBugReport report(
                  ConcurrencyBugType::ATOMICITY_VIOLATION, Desc,
                  BugDescription::BI_MEDIUM, BugDescription::BC_WARNING);
              report.addStep(I1, "Access 1 in Critical Section 1");
              report.addStep(I2, "Access 2 in Critical Section 2");
              Reports.push_back(std::move(report));
              reportedPair = true;
              break;
            }
            if (reportedPair)
              break;
          }
        }
      }
    }
  }

  // Phase 2: 3-access unserializable interleaving detection (R-W-R, R-W-W,
  // W-W-R, W-R-W, W-W-W).
  struct AccessRecord {
    const Instruction *Inst = nullptr;
    const Value *Loc = nullptr;
    const Value *Base = nullptr;
    const Function *Func = nullptr;
    uint64_t SizeBytes = 0;
    bool IsWrite = false;
    bool IsAtomic = false;
    bool HasLock = false;
    mhp::ThreadID Tid = 0;
  };
  std::vector<AccessRecord> sharedAccesses;
  std::unordered_map<mhp::ThreadID, bool> threadSelfOverlaps;

  constexpr mhp::ThreadID kUnknownThread =
      std::numeric_limits<mhp::ThreadID>::max();
  for (Function &F : m_module) {
    if (F.isDeclaration())
      continue;
    for (Instruction &I : instructions(F)) {
      if (!isMemoryAccess(&I))
        continue;
      const auto operands = getAtomicityAccessOperands(&I, DL);
      if (operands.empty())
        continue;
      const mhp::ThreadID tid = m_mhpAnalysis->getThreadID(&I);
      const bool selfOverlap =
          (tid == kUnknownThread) || m_mhpAnalysis->mayHappenInParallel(&I, &I);
      const bool hasLock =
          m_locksetAnalysis && !m_locksetAnalysis->getMayLockSetAt(&I).empty();
      const bool isAtomic = isAtomicInst(I);
      for (const AtomicityAccessOperand &op : operands) {
        if (isDefinitelyThreadLocal(&I, op.ptr))
          continue;
        auto &selfEntry = threadSelfOverlaps[tid];
        selfEntry = selfEntry || selfOverlap;
        const Value *base = getUnderlyingObject(op.ptr);
        sharedAccesses.push_back({&I, op.ptr, base, &F, op.sizeBytes,
                                  op.isWrite, isAtomic, hasLock, tid});
      }
    }
  }

  bool anySelfOverlap = false;
  for (const auto &kv : threadSelfOverlaps) {
    if (kv.second) {
      anySelfOverlap = true;
      break;
    }
  }
  const size_t minRequiredAccesses = anySelfOverlap ? 2 : 3;
  if (sharedAccesses.size() < minRequiredAccesses ||
      (threadSelfOverlaps.size() == 1 && !anySelfOverlap)) {
    return Reports;
  }

  // Bucket accesses by underlying / points-to base object with cached
  // getPointsToSet and wide-access separation (mirrors DataRaceChecker so wide
  // pointers never cause quadratic bucket explosion).
  constexpr size_t kMaxDirectBucketFanout = 64;
  DenseMap<const Value *, size_t> baseToId;
  std::vector<std::vector<size_t>> buckets;
  auto getBaseId = [&](const Value *b) -> size_t {
    auto it = baseToId.find(b);
    if (it != baseToId.end())
      return it->second;
    size_t id = buckets.size();
    baseToId.try_emplace(b, id);
    buckets.emplace_back();
    return id;
  };

  DenseMap<const Value *, std::vector<size_t>> ptsCache;
  std::vector<size_t> wideAccesses;

  for (size_t idx = 0; idx < sharedAccesses.size(); ++idx) {
    const AccessRecord &rec = sharedAccesses[idx];
    if (!m_aliasAnalysis) {
      buckets[getBaseId(nullptr)].push_back(idx);
      continue;
    }
    SmallVector<const Value *, 4> underlyingBases;
    if (rec.Loc->getType()->isPointerTy()) {
      getUnderlyingObjects(rec.Loc, underlyingBases);
    }
    if (underlyingBases.empty() && rec.Base) {
      underlyingBases.push_back(rec.Base);
    }

    bool addedWide = false;
    for (const Value *base : underlyingBases) {
      if (!base)
        continue;
      const size_t baseId = getBaseId(base);
      buckets[baseId].push_back(idx);

      if (isa<GlobalVariable>(base) || isa<AllocaInst>(base))
        continue;

      if (!base->getType()->isPointerTy()) {
        if (!addedWide) {
          addedWide = true;
          wideAccesses.push_back(idx);
        }
        continue;
      }

      const Value *ptsKey =
          (rec.Loc != base && rec.Loc->getType()->isPointerTy()) ? rec.Loc
                                                                 : base;
      auto ptsIt = ptsCache.find(ptsKey);
      if (ptsIt == ptsCache.end()) {
        std::vector<size_t> targetIds;
        std::vector<const Value *> pts;
        bool hasPts =
            m_aliasAnalysis->getPointsToSet(ptsKey, pts) && !pts.empty();
        if (!hasPts && ptsKey != base) {
          pts.clear();
          hasPts = m_aliasAnalysis->getPointsToSet(base, pts) && !pts.empty();
        }
        if (hasPts) {
          targetIds.reserve(pts.size());
          for (const Value *target : pts) {
            SmallVector<const Value *, 2> targetBases;
            if (target && target->getType()->isPointerTy()) {
              getUnderlyingObjects(target, targetBases);
            }
            if (targetBases.empty()) {
              if (const Value *tb = getUnderlyingObject(target))
                targetBases.push_back(tb);
            }
            for (const Value *targetBase : targetBases) {
              if (targetBase && targetBase != base &&
                  !isa<ConstantPointerNull>(targetBase) &&
                  !isa<UndefValue>(targetBase)) {
                targetIds.push_back(getBaseId(targetBase));
              }
            }
          }
          std::sort(targetIds.begin(), targetIds.end());
          targetIds.erase(std::unique(targetIds.begin(), targetIds.end()),
                          targetIds.end());
        }
        ptsIt = ptsCache.try_emplace(ptsKey, std::move(targetIds)).first;
      }
      const auto &targetIds = ptsIt->second;
      if (targetIds.empty() || targetIds.size() > kMaxDirectBucketFanout) {
        if (!addedWide) {
          addedWide = true;
          wideAccesses.push_back(idx);
        }
      } else {
        for (size_t tid : targetIds) {
          buckets[tid].push_back(idx);
        }
      }
    }
  }

  DenseMap<const Function *, std::unique_ptr<FunctionReachability>> reachCache;
  auto getReach = [&](const Function *F) -> FunctionReachability & {
    auto &entry = reachCache[F];
    if (!entry)
      entry = std::make_unique<FunctionReachability>(*F);
    return *entry;
  };

  auto inSameCriticalSectionForLock = [&](const Instruction *A1,
                                          const Instruction *A2,
                                          LockID lock,
                                          bool requireExclusive) -> bool {
    if (!lock || !m_locksetAnalysis)
      return false;
    auto it1 = instToCS.find(A1);
    auto it2 = instToCS.find(A2);
    if (it1 == instToCS.end() || it2 == instToCS.end())
      return false;
    for (const auto &[cs1, l1] : it1->second) {
      if (!l1 || !m_locksetAnalysis->locksMustMatch(l1, lock))
        continue;
      if (requireExclusive && m_threadAPI &&
          m_threadAPI->isReadLockAcquire(cs1->Acquire) &&
          !m_threadAPI->isWriteLockAcquire(cs1->Acquire)) {
        continue;
      }
      for (const auto &[cs2, l2] : it2->second) {
        if (cs1 == cs2)
          return true;
      }
    }
    return false;
  };

  struct ContinuousLock {
    LockID lock = nullptr;
    bool exclusive = false;
  };

  // Compute all locks continuously must-held along every path from A1 to A2.
  // A continuously-held lock prevents an interleaver AK from running between A1
  // and A2 ONLY when AK itself must-holds that lock in a conflicting mode.
  auto collectContinuousLocks = [&](const Instruction *A1,
                                    const Instruction *A2,
                                    FunctionReachability &reach)
      -> SmallVector<ContinuousLock, 4> {
    SmallVector<ContinuousLock, 4> result;
    if (!m_locksetAnalysis)
      return result;

    auto lockMatchesAny = [&](LockID target, const LockSet &set) -> bool {
      for (LockID other : set) {
        if (m_locksetAnalysis->locksMustMatch(target, other))
          return true;
      }
      return false;
    };

    LockSet mustWrite1 = m_locksetAnalysis->getMustWriteLockSetAt(A1);
    LockSet mustWrite2 = m_locksetAnalysis->getMustWriteLockSetAt(A2);
    for (LockID l1 : mustWrite1) {
      if (!lockMatchesAny(l1, mustWrite2))
        continue;
      if (inSameCriticalSectionForLock(A1, A2, l1, /*requireExclusive=*/true) ||
          !hasUnprotectedGapBetween(A1, A2, l1, m_locksetAnalysis, reach,
                                    /*requireExclusive=*/true)) {
        result.push_back({l1, true});
      }
    }

    LockSet mustRead1 = m_locksetAnalysis->getMustReadLockSetAt(A1);
    LockSet mustRead2 = m_locksetAnalysis->getMustReadLockSetAt(A2);
    for (LockID l1 : mustRead1) {
      if (lockMatchesAny(l1, mustWrite1) || !lockMatchesAny(l1, mustRead2))
        continue;
      if (inSameCriticalSectionForLock(A1, A2, l1,
                                       /*requireExclusive=*/false) ||
          !hasUnprotectedGapBetween(A1, A2, l1, m_locksetAnalysis, reach,
                                    /*requireExclusive=*/false)) {
        result.push_back({l1, false});
      }
    }
    return result;
  };

  auto continuousLocksExcludeInterleaver =
      [&](const SmallVector<ContinuousLock, 4> &contLocks,
          const Instruction *AK) -> bool {
    if (contLocks.empty() || !m_locksetAnalysis)
      return false;
    LockSet akMustWrite = m_locksetAnalysis->getMustWriteLockSetAt(AK);
    for (const ContinuousLock &cl : contLocks) {
      if (cl.exclusive) {
        // Exclusive lock continuously held across [A1, A2] excludes any
        // interleaver that must-holds the same lock (read or write).
        if (m_locksetAnalysis->mustHoldLock(AK, cl.lock))
          return true;
      } else {
        // Shared read-lock continuously held across [A1, A2] excludes an
        // interleaver only if the interleaver must-holds it exclusively.
        for (LockID akLock : akMustWrite) {
          if (m_locksetAnalysis->locksMustMatch(cl.lock, akLock))
            return true;
        }
      }
    }
    return false;
  };

  auto isUnserializableTriple = [](bool w1, bool wk, bool w2) -> const char * {
    if (!w1 && wk && !w2)
      return "R-W-R (non-repeatable read)";
    if (!w1 && wk && w2)
      return "R-W-W (check-then-act / lost update)";
    if (w1 && wk && !w2)
      return "W-W-R (overwritten before read)";
    if (w1 && !wk && w2)
      return "W-R-W (intermediate write exposed to concurrent read)";
    if (w1 && wk && w2)
      return "W-W-W (interleaved compound write)";
    return nullptr;
  };

  std::set<std::pair<const Instruction *, const char *>> reportedFirstPattern;
  std::set<std::tuple<const Function *, const Value *, const char *>>
      reportedFuncBasePattern;

  // Also check wide/unknown-PTS accesses together as a bucket so pairs of
  // aliasing wide accesses in the same function can form (A1, A2).
  if (!wideAccesses.empty()) {
    buckets.push_back(wideAccesses);
  }

  for (auto &bucket : buckets) {
    if (bucket.size() + wideAccesses.size() < minRequiredAccesses ||
        bucket.empty())
      continue;
    std::sort(bucket.begin(), bucket.end());
    bucket.erase(std::unique(bucket.begin(), bucket.end()), bucket.end());

    bool hasWrite = false;
    bool hasMultiThreadOrSelfOverlap = false;
    const mhp::ThreadID firstTid = sharedAccesses[bucket[0]].Tid;
    if (threadSelfOverlaps[firstTid])
      hasMultiThreadOrSelfOverlap = true;

    DenseMap<const Function *, SmallVector<size_t, 4>> perFunc;
    SmallVector<size_t, 8> writeInterleavers;
    SmallVector<size_t, 8> readInterleavers;
    DenseSet<size_t> registeredInterleavers;

    DenseSet<size_t> inPerFunc;
    auto registerCandidate = [&](size_t idx, bool addToPerFunc) {
      const AccessRecord &rec = sharedAccesses[idx];
      if (registeredInterleavers.insert(idx).second) {
        if (rec.IsWrite) {
          hasWrite = true;
          writeInterleavers.push_back(idx);
        } else {
          readInterleavers.push_back(idx);
        }
      }
      if (!hasMultiThreadOrSelfOverlap &&
          (rec.Tid != firstTid || threadSelfOverlaps[rec.Tid])) {
        hasMultiThreadOrSelfOverlap = true;
      }
      if (addToPerFunc && inPerFunc.insert(idx).second) {
        perFunc[rec.Func].push_back(idx);
      }
    };

    for (size_t idx : bucket)
      registerCandidate(idx, true);
    for (size_t idx : wideAccesses) {
      // If a wide/unknown-PTS access lives in a function that also touches this
      // bucket directly, include it in perFunc so mixed (direct, wide) pairs
      // (A1, A2) in the same function are checked too.
      const bool sameFuncAsBucket =
          perFunc.count(sharedAccesses[idx].Func) != 0;
      registerCandidate(idx, sameFuncAsBucket);
    }

    if (!hasWrite || !hasMultiThreadOrSelfOverlap)
      continue;

    for (const auto &funcEntry : perFunc) {
      const Function *F1 = funcEntry.first;
      const auto &funcAccesses = funcEntry.second;
      if (funcAccesses.size() < 2)
        continue;

      FunctionReachability &reach = getReach(F1);
      const PostDominatorTree &PDT = getPostDomTree(F1);

      for (size_t a = 0; a < funcAccesses.size(); ++a) {
        const AccessRecord &A1 = sharedAccesses[funcAccesses[a]];

        for (size_t b = 0; b < funcAccesses.size(); ++b) {
          if (b == a)
            continue;
          const AccessRecord &A2 = sharedAccesses[funcAccesses[b]];

          // Require an atomicity relationship between A1 and A2:
          // (1) split critical section or mixed lock protection,
          // (2) atomic operation pair (e.g., atomic load + atomic store),
          // (3) memory RAW/WAW dependence (A1 writes overlapping location),
          // (4) local data/control dependence (check-then-act / RMW), or
          // (5) common downstream consumer of two reads (R-W-R).
          const bool lockOrAtomicPair =
              A1.HasLock || A2.HasLock || A1.IsAtomic || A2.IsAtomic;
          if (!reach.canReach(A1.Inst, A2.Inst))
            continue;
          if (!locationsMayOverlap(A1.Loc, A1.SizeBytes, A2.Loc, A2.SizeBytes))
            continue;
          const bool hasRel =
              lockOrAtomicPair || A1.IsWrite ||
              hasLocalDataOrControlDependence(A1.Inst, A2.Inst, PDT, reach) ||
              (!A1.IsWrite && !A2.IsWrite &&
               haveCommonDownstreamConsumer(A1.Inst, A2.Inst));
          if (!hasRel)
            continue;

          const auto continuousLocks =
              collectContinuousLocks(A1.Inst, A2.Inst, reach);

          auto findWitness = [&](const SmallVector<size_t, 8> &pool)
              -> std::pair<const Instruction *, const char *> {
            for (size_t kIdx : pool) {
              const AccessRecord &AK = sharedAccesses[kIdx];
              const bool sameStaticInst =
                  (AK.Inst == A1.Inst || AK.Inst == A2.Inst);
              // A multi-instance thread function (e.g. worker() spawned twice)
              // can interleave its own static access instruction from a sibling
              // thread instance between A1 and A2.
              if (sameStaticInst &&
                  !m_mhpAnalysis->mayHappenInParallel(AK.Inst, AK.Inst))
                continue;
              const char *pat =
                  isUnserializableTriple(A1.IsWrite, AK.IsWrite, A2.IsWrite);
              if (!pat)
                continue;
              if (continuousLocksExcludeInterleaver(continuousLocks, AK.Inst))
                continue;
              if (!locationsMayOverlap(A1.Loc, A1.SizeBytes, AK.Loc,
                                       AK.SizeBytes))
                continue;
              if (!(m_mhpAnalysis->mayHappenInParallel(A1.Inst, AK.Inst) ||
                    m_mhpAnalysis->mayHappenInParallel(A2.Inst, AK.Inst)))
                continue;
              if (m_happensBeforeAnalysis && !sameStaticInst &&
                  (m_happensBeforeAnalysis->happensBefore(AK.Inst, A1.Inst) ||
                   m_happensBeforeAnalysis->happensBefore(A2.Inst, AK.Inst)))
                continue;
              return {AK.Inst, pat};
            }
            return {nullptr, nullptr};
          };

          // Try write interleavers first (cover R-W-R, R-W-W, W-W-R, W-W-W),
          // and read interleavers only when both A1 and A2 are writes (W-R-W).
          auto [witnessInterleaver, patternName] =
              findWitness(writeInterleavers);
          if (!witnessInterleaver && A1.IsWrite && A2.IsWrite) {
            std::tie(witnessInterleaver, patternName) =
                findWitness(readInterleavers);
          }
          if (!witnessInterleaver)
            continue;

          if (!reportedFirstPattern.emplace(A1.Inst, patternName).second)
            continue;
          if (!reportedFuncBasePattern
                   .emplace(F1, A1.Base, patternName)
                   .second) {
            continue;
          }

          std::string Desc = std::string("Potential atomicity violation [") +
                             patternName + "] between " + formatLoc(*A1.Inst) +
                             " and " + formatLoc(*A2.Inst) +
                             " interleaved by " +
                             formatLoc(*witnessInterleaver);
          ConcurrencyBugReport report(ConcurrencyBugType::ATOMICITY_VIOLATION,
                                      Desc, BugDescription::BI_MEDIUM,
                                      BugDescription::BC_WARNING);
          report.addStep(A1.Inst, "First access in atomic region candidate");
          report.addStep(witnessInterleaver,
                         "Interleaving concurrent access from another thread");
          report.addStep(A2.Inst, "Second access in atomic region candidate");
          Reports.push_back(std::move(report));
        }
      }
    }
  }

  return Reports;
}

// Returns true if two non-write reads A1 and A2 feed a common downstream
// instruction (classic R-W-R non-repeatable read, e.g. `x + x` or `x == x`).
bool haveCommonDownstreamConsumer(const Instruction *A1,
                                  const Instruction *A2) {
  if (!A1 || !A2 || A1 == A2 || A1->getType()->isVoidTy() ||
      A2->getType()->isVoidTy() || A1->getFunction() != A2->getFunction())
    return false;

  auto collectForwardUses = [](const Instruction *root,
                               DenseSet<const Instruction *> &out) {
    SmallVector<const Value *, 16> wl;
    wl.push_back(root);
    unsigned budget = 32;
    while (!wl.empty() && budget-- > 0) {
      const Value *cur = wl.pop_back_val();
      for (const User *u : cur->users()) {
        const auto *uInst = dyn_cast<Instruction>(u);
        if (!uInst || uInst->getFunction() != root->getFunction())
          continue;
        if (out.insert(uInst).second &&
            (isa<CastInst>(uInst) || isa<BinaryOperator>(uInst) ||
             isa<UnaryOperator>(uInst) || isa<ICmpInst>(uInst) ||
             isa<FCmpInst>(uInst) || isa<SelectInst>(uInst) ||
             isa<PHINode>(uInst) || isa<GetElementPtrInst>(uInst))) {
          wl.push_back(uInst);
        }
      }
    }
  };

  DenseSet<const Instruction *> uses1;
  collectForwardUses(A1, uses1);
  if (uses1.empty())
    return false;

  SmallVector<const Value *, 16> wl;
  DenseSet<const Instruction *> seen2;
  wl.push_back(A2);
  unsigned budget = 32;
  while (!wl.empty() && budget-- > 0) {
    const Value *cur = wl.pop_back_val();
    for (const User *u : cur->users()) {
      const auto *uInst = dyn_cast<Instruction>(u);
      if (!uInst || uInst->getFunction() != A2->getFunction())
        continue;
      if (uses1.count(uInst))
        return true;
      if (seen2.insert(uInst).second &&
          (isa<CastInst>(uInst) || isa<BinaryOperator>(uInst) ||
           isa<UnaryOperator>(uInst) || isa<ICmpInst>(uInst) ||
           isa<FCmpInst>(uInst) || isa<SelectInst>(uInst) ||
           isa<PHINode>(uInst) || isa<GetElementPtrInst>(uInst))) {
        wl.push_back(uInst);
      }
    }
  }
  return false;
}

} // namespace concurrency
