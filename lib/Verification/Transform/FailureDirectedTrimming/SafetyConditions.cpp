#include "Verification/Transform/FailureDirectedTrimming/FailureDirectedTrimmingImpl.h"

#include <llvm/ADT/SetVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>

using namespace llvm;

// Safety condition inference (paper §4, Figure 3).
//
// Judgment: Λ, Υ, Φ ⊢ s : Φ'  (with aliasing oracle Λ, summary env Υ; Φ' ⇒
// wp(s, Φ) if s terminates). The analysis computes formulas sufficient for
// avoiding assertion failures from a given program point onward (verifier
// model: executions terminate on assert/assume violation).
//
// Key result maps:
//   - Res.BeforeInst[I]  : safety condition immediately before I (paper Φ' at
//   each statement)
//   - Res.PreAfterPhi[BB]: safety condition at BB entry after PHIs (for edge
//   merge + PHI substitution)
//   - Res.Summary        : procedure summary (paper rule (10); used at
//   callsites per rule (6))
//
// Formulas are intentionally conservative (stronger than necessary), so bounded
// iteration is sound. The trimming pass negates them to obtain necessary
// conditions for failure (paper §5, Theorem 5.1).

namespace {

static ExprRef rebuildNode(const ExprFactory &F, const Expr *E,
                           ArrayRef<ExprRef> Kids) {
  switch (E->Kind) {
  case ExprKind::Not:
    return F.not_(Kids[0]);
  case ExprKind::And:
    return F.and_(Kids);
  case ExprKind::Or:
    return F.or_(Kids);
  case ExprKind::Add:
    return F.add(Kids[0], Kids[1]);
  case ExprKind::Sub:
    return F.sub(Kids[0], Kids[1]);
  case ExprKind::Mul:
    return F.mul(Kids[0], Kids[1]);
  case ExprKind::BAnd:
    return F.band(Kids[0], Kids[1]);
  case ExprKind::BOr:
    return F.bor(Kids[0], Kids[1]);
  case ExprKind::BXor:
    return F.bxor(Kids[0], Kids[1]);
  case ExprKind::Shl:
    return F.shl(Kids[0], Kids[1]);
  case ExprKind::LShr:
    return F.lshr(Kids[0], Kids[1]);
  case ExprKind::AShr:
    return F.ashr(Kids[0], Kids[1]);
  case ExprKind::UDiv:
    return F.udiv(Kids[0], Kids[1]);
  case ExprKind::SDiv:
    return F.sdiv(Kids[0], Kids[1]);
  case ExprKind::URem:
    return F.urem(Kids[0], Kids[1]);
  case ExprKind::SRem:
    return F.srem(Kids[0], Kids[1]);
  case ExprKind::ICmp:
    return F.icmp(E->Pred, Kids[0], Kids[1]);
  case ExprKind::Select:
    return F.select(Kids[0], Kids[1], Kids[2]);
  case ExprKind::Deref:
    return F.deref(Kids[0], E->DerefValueTy);
  case ExprKind::Cast:
    return F.cast(E->CastOp, E->Ty, Kids[0]);
  case ExprKind::Gep:
    return F.gep(E->GepSourceEltTy, E->GepInBounds, Kids[0], Kids.slice(1),
                 E->Ty);
  case ExprKind::Forall:
    return F.forall(E->BoundId, E->DerefValueTy, Kids[0]);
  case ExprKind::Exists:
    return F.exists(E->BoundId, E->DerefValueTy, Kids[0]);
  case ExprKind::BoolConst:
  case ExprKind::IntConst:
  case ExprKind::Var:
  case ExprKind::BoundVar:
    return E;
  }
  return E;
}

} // namespace

ExprRef storeOp(const ExprFactory &F, BoundVarManager &BVM,
                const LazyAliasAnalysis &AA, const Instruction *CtxI,
                uint64_t TagBase, ExprRef Ptr, Type *StoredValTy,
                ExprRef NewVal, ExprRef Phi) {
  // Paper rule (4) and Def. *Store operation*: store(drf(α), e, Λ, Φ) =
  //   Φ[e/drf(α)] ∧ ⋀_{αᵢ ∈ A \ {α}} αᵢ ≠ α,  where A = aliases(α, Λ) ∩
  //   derefs(Φ).
  // LLVM-IR analogue: rewrite Φ into a precondition sound under aliasing.
  //
  // 1) Replace drf(Ptr) in Φ with NewVal (same stored type).
  // 2) For every other drf(Loc) in Φ that may alias Ptr, add Loc ≠ Ptr
  // (disambiguation). 3) If Φ contains drf(Ptr) with a different value type,
  // use fresh bound var + outer ∀.
  if (!Ptr || !StoredValTy || !NewVal || !Phi || !Phi->hasDeref())
    return Phi;

  SmallVector<std::pair<Type *, uint32_t>, 4> MismatchIds;
  SmallDenseMap<Type *, uint32_t, 4> MismatchMap;
  SmallSetVector<ExprRef, 8> DerefLocs;
  DenseMap<const Expr *, ExprRef> Memo;
  const bool PtrIsPtrTy = (Ptr->Ty && Ptr->Ty->isPointerTy());

  auto Replace = [&](auto &Self, const ExprRef &E) -> ExprRef {
    if (!E || !E->hasDeref())
      return E;
    auto MIt = Memo.find(E);
    if (MIt != Memo.end())
      return MIt->second;

    ExprRef Res = E;
    if (E->Kind == ExprKind::Deref) {
      if (!E->Args.empty()) {
        ExprRef OrigLoc = E->Args[0];
        if (PtrIsPtrTy && OrigLoc && OrigLoc != Ptr && OrigLoc->Ty &&
            OrigLoc->Ty->isPointerTy()) {
          DerefLocs.insert(OrigLoc);
        }
        ExprRef KidPtr = Self(Self, OrigLoc);
        if (KidPtr == Ptr) {
          if (E->DerefValueTy == StoredValTy) {
            Res = NewVal;
          } else if (CtxI && E->DerefValueTy) {
            uint32_t Id = BVM.getId(CtxI, TagBase, E->DerefValueTy);
            if (MismatchMap.try_emplace(E->DerefValueTy, Id).second)
              MismatchIds.push_back({E->DerefValueTy, Id});
            Res = F.boundVar(Id, E->DerefValueTy);
          }
        } else if (KidPtr != OrigLoc) {
          Res = F.deref(KidPtr, E->DerefValueTy);
        }
      }
      Memo.try_emplace(E, Res);
      return Res;
    }

    if (!E->Args.empty()) {
      SmallVector<ExprRef, 8> Kids;
      Kids.reserve(E->Args.size());
      bool AnyChanged = false;
      for (ExprRef C : E->Args) {
        ExprRef NC = Self(Self, C);
        if (NC != C)
          AnyChanged = true;
        Kids.push_back(NC);
      }
      if (AnyChanged)
        Res = rebuildNode(F, E, Kids);
    }

    Memo.try_emplace(E, Res);
    return Res;
  };

  ExprRef SubstPhi = Replace(Replace, Phi);

  ExprRef Out = SubstPhi;
  if (PtrIsPtrTy && !DerefLocs.empty()) {
    SmallVector<ExprRef, 8> Conjs;
    Conjs.reserve(1 + DerefLocs.size());
    Conjs.push_back(SubstPhi);
    for (ExprRef Loc : DerefLocs) {
      if (!mayAliasPtrExpr(Loc, Ptr, AA))
        continue;
      if (ExprRef Ne = icmpPtr(F, CmpInst::ICMP_NE, Loc, Ptr))
        Conjs.push_back(Ne);
    }
    if (Conjs.size() > 1)
      Out = F.and_(Conjs);
  }

  // If Φ contains deref(Ptr) terms of a different LLVM type than the current
  // store, we conservatively model those views as arbitrary.
  for (const auto &KV : MismatchIds) {
    Out = F.forall(KV.second, KV.first, Out);
  }

  return Out;
}

// -----------------------------------------------------------------------------
// buildValueExpr, asBoolExpr, buildRhsExpr, havocVar, icmpPtr
// -----------------------------------------------------------------------------
ExprRef buildValueExpr(const ExprFactory &F, const Value *V) {
  if (auto *CI = dyn_cast<ConstantInt>(V)) {
    return F.intConst(CI->getValue(), cast<IntegerType>(CI->getType()));
  }
  return F.var(V);
}

ExprRef asBoolExpr(const ExprFactory &F, ExprRef E) {
  if (!E || !E->Ty)
    return nullptr;
  if (E->Ty->isIntegerTy(1))
    return E;
  if (auto *IT = dyn_cast<IntegerType>(E->Ty)) {
    APInt Z(IT->getBitWidth(), 0);
    return F.icmp(CmpInst::ICMP_NE, E, F.intConst(Z, IT));
  }
  if (E->Ty->isPointerTy()) {
    auto *Null = ConstantPointerNull::get(cast<PointerType>(E->Ty));
    return F.icmp(CmpInst::ICMP_NE, E, F.var(Null));
  }
  return nullptr;
}

ExprRef buildRhsExpr(const ExprFactory &F, const Instruction *I) {
  if (auto *BO = dyn_cast<BinaryOperator>(I)) {
    if (!BO->getType()->isIntegerTy())
      return nullptr;
    ExprRef A = buildValueExpr(F, BO->getOperand(0));
    ExprRef B = buildValueExpr(F, BO->getOperand(1));
    switch (BO->getOpcode()) {
    case Instruction::Add:
      return F.add(A, B);
    case Instruction::Sub:
      return F.sub(A, B);
    case Instruction::Mul:
      return F.mul(A, B);
    case Instruction::And:
      return F.band(A, B);
    case Instruction::Or:
      return F.bor(A, B);
    case Instruction::Xor:
      return F.bxor(A, B);
    case Instruction::Shl:
      return FDTrimModelUBOps ? F.shl(A, B) : nullptr;
    case Instruction::LShr:
      return FDTrimModelUBOps ? F.lshr(A, B) : nullptr;
    case Instruction::AShr:
      return FDTrimModelUBOps ? F.ashr(A, B) : nullptr;
    case Instruction::UDiv:
      return FDTrimModelUBOps ? F.udiv(A, B) : nullptr;
    case Instruction::SDiv:
      return FDTrimModelUBOps ? F.sdiv(A, B) : nullptr;
    case Instruction::URem:
      return FDTrimModelUBOps ? F.urem(A, B) : nullptr;
    case Instruction::SRem:
      return FDTrimModelUBOps ? F.srem(A, B) : nullptr;
    default:
      return nullptr;
    }
  }

  if (auto *Cmp = dyn_cast<ICmpInst>(I)) {
    ExprRef A = buildValueExpr(F, Cmp->getOperand(0));
    ExprRef B = buildValueExpr(F, Cmp->getOperand(1));
    return F.icmp(Cmp->getPredicate(), A, B);
  }

  if (auto *SI = dyn_cast<SelectInst>(I)) {
    ExprRef Cond = buildValueExpr(F, SI->getCondition());
    ExprRef T = buildValueExpr(F, SI->getTrueValue());
    ExprRef Fv = buildValueExpr(F, SI->getFalseValue());
    return F.select(Cond, T, Fv);
  }

  if (auto *LI = dyn_cast<LoadInst>(I)) {
    ExprRef Ptr = buildValueExpr(F, LI->getPointerOperand());
    return F.deref(Ptr, LI->getType());
  }

  if (auto *CI = dyn_cast<CastInst>(I)) {
    ExprRef Src = buildValueExpr(F, CI->getOperand(0));
    return F.cast(static_cast<Instruction::CastOps>(CI->getOpcode()),
                  CI->getType(), Src);
  }

  if (auto *G = dyn_cast<GetElementPtrInst>(I)) {
    ExprRef Base = buildValueExpr(F, G->getPointerOperand());
    SmallVector<ExprRef, 8> Idxs;
    Idxs.reserve(G->getNumIndices());
    for (const auto *IdxIt = G->idx_begin(); IdxIt != G->idx_end(); ++IdxIt)
      Idxs.push_back(buildValueExpr(F, *IdxIt));
    return F.gep(G->getSourceElementType(), G->isInBounds(), Base, Idxs,
                 G->getType());
  }

  return nullptr;
}

ExprRef havocVar(const ExprFactory &F, BoundVarManager &BVM,
                 const Instruction *I, uint64_t Tag, Type *Ty, const Value *V,
                 ExprRef Phi) {
  if (!Phi || !Phi->hasVar())
    return Phi;
  uint32_t Id = BVM.getId(I, Tag, Ty);
  ExprRef BV = F.boundVar(Id, Ty);
  ExprRef Body = substituteSingleVar(F, Phi, V, BV);
  if (Body == Phi)
    return Phi;
  return F.forall(Id, Ty, Body);
}

ExprRef icmpPtr(const ExprFactory &F, CmpInst::Predicate Pred, ExprRef A,
                ExprRef B) {
  if (!A || !B || !A->Ty || !B->Ty)
    return nullptr;
  if (!A->Ty->isPointerTy() || !B->Ty->isPointerTy() || A->Ty == B->Ty)
    return F.icmp(Pred, A, B);

  auto *PTA = cast<PointerType>(A->Ty);
  auto *PTB = cast<PointerType>(B->Ty);
  if (PTA->getAddressSpace() != PTB->getAddressSpace()) {
    if (Pred == CmpInst::ICMP_EQ)
      return F.boolConst(false);
    if (Pred == CmpInst::ICMP_NE)
      return F.boolConst(true);
    return nullptr;
  }

  Type *I8PtrTy = Type::getInt8PtrTy(F.Ctx, PTA->getAddressSpace());
  ExprRef A2 = F.cast(Instruction::BitCast, I8PtrTy, A);
  ExprRef B2 = F.cast(Instruction::BitCast, I8PtrTy, B);
  return F.icmp(Pred, A2, B2);
}

// -----------------------------------------------------------------------------
// storeTransfer, havocDerefLocation, summaryOf, callTransfer
// -----------------------------------------------------------------------------
ExprRef storeTransfer(const ExprFactory &F, BoundVarManager &BVM,
                      const LazyAliasAnalysis &AA, const Instruction *I,
                      const StoreInst *SI, ExprRef Phi) {
  if (!Phi || !Phi->hasDeref())
    return Phi;
  ExprRef Ptr = buildValueExpr(F, SI->getPointerOperand());
  ExprRef Val = buildValueExpr(F, SI->getValueOperand());
  uint64_t TagBase = llvm::hash_combine(
      reinterpret_cast<uintptr_t>(SI),
      reinterpret_cast<uintptr_t>(SI->getPointerOperand()),
      reinterpret_cast<uintptr_t>(SI->getValueOperand()->getType()));
  return storeOp(F, BVM, AA, I, /*TagBase=*/300 + TagBase, Ptr,
                 SI->getValueOperand()->getType(), Val, Phi);
}

// Paper Def. *Havoc operation*: havoc(drf(α), Λ, Φ) = ∀v_new . store(drf(α),
// v_new, Λ, Φ).
ExprRef havocDerefLocation(const ExprFactory &F, BoundVarManager &BVM,
                           const LazyAliasAnalysis &AA, const Instruction *I,
                           uint64_t Tag, ExprRef Ptr, Type *ValTy,
                           ExprRef Phi) {
  if (!Ptr || !ValTy || !Phi || !Phi->hasDeref())
    return Phi;

  uint32_t Id = BVM.getId(I, Tag, ValTy);
  ExprRef BV = F.boundVar(Id, ValTy);
  ExprRef Body = storeOp(F, BVM, AA, I, /*TagBase=*/Tag, Ptr, ValTy, BV, Phi);
  if (Body == Phi || !exprContainsBoundVar(Body, Id))
    return Body;
  return F.forall(Id, ValTy, Body);
}

// Paper Def. *Procedure summary*: summary(f, Υ, v̄) = Υ(f)[v̄/v_in] if f ∈
// dom(Υ), else false if hasAsrts(f), else true.
ExprRef summaryOf(const ExprFactory &F, const SummaryEnv &Env,
                  const HasAsrtsEnv &Has, const Function *Callee,
                  ArrayRef<ExprRef> Actuals) {
  if (!Callee)
    return F.boolConst(false);

  auto It = Env.Summaries.find(Callee);
  if (It != Env.Summaries.end()) {
    ExprRef Sum = It->second;
    if (!Sum || Sum->Kind == ExprKind::BoolConst || !Sum->hasVar() ||
        Callee->arg_empty())
      return Sum;
    Subst S;
    unsigned idx = 0;
    for (auto &Arg : Callee->args()) {
      if (idx < Actuals.size())
        S.Vars[&Arg] = Actuals[idx];
      ++idx;
    }
    if (S.Vars.empty())
      return Sum;
    return substitute(F, Sum, S);
  }

  auto It2 = Has.HasAsrts.find(Callee);
  bool CalleeHasAsrts = (It2 != Has.HasAsrts.end()) ? It2->second : false;
  return CalleeHasAsrts ? F.boolConst(false) : F.boolConst(true);
}

// Paper rule (6): v := call prc(v_act) → Φ' = Φ_s ∧ summary(prc, Υ, v_act),
// where Φ_s = ∀v . havoc(ᾱ, Λ, Φ), ᾱ = modLocs(prc, Λ). We approximate ᾱ by
// havocking return value and derefs in Φ that may be modified
// (onlyAccessesArgMemory heuristic).
ExprRef callTransfer(const ExprFactory &F, BoundVarManager &BVM,
                     const LazyAliasAnalysis &AA, const SummaryEnv &Env,
                     const HasAsrtsEnv &Has, const CallBase *CB, ExprRef Phi) {
  if (!CB)
    return Phi;
  const Function *Callee = getDirectCalledFunctionMatchingType(*CB);

  // Compute callee summary first: if false, the whole conjunction is false
  // regardless of return/heap havoc.
  ExprRef Sum = nullptr;
  if (!Callee) {
    Sum = F.boolConst(false);
  } else {
    auto SIt = Env.Summaries.find(Callee);
    if (SIt != Env.Summaries.end()) {
      ExprRef RawSum = SIt->second;
      if (!RawSum || RawSum->Kind == ExprKind::BoolConst || !RawSum->hasVar() ||
          Callee->arg_empty()) {
        Sum = RawSum;
      } else {
        SmallVector<ExprRef, 8> Actuals;
        Actuals.reserve(CB->arg_size());
        for (auto &A : CB->args())
          Actuals.push_back(buildValueExpr(F, A.get()));
        Sum = summaryOf(F, Env, Has, Callee, Actuals);
      }
    } else {
      auto HIt = Has.HasAsrts.find(Callee);
      bool CalleeHasAsrts = (HIt != Has.HasAsrts.end()) ? HIt->second : false;
      Sum = CalleeHasAsrts ? F.boolConst(false) : F.boolConst(true);
    }
  }

  if (Sum == F.boolConst(false))
    return Sum;

  // Modular call: havoc return (rule (5)-style), havoc modified derefs (Def.
  // Havoc), then conjoin summary (Def. Procedure summary). Sound; not full
  // mod/ref.
  ExprRef Out = Phi;
  if (Out == F.boolConst(false))
    return Out;

  if (!CB->getType()->isVoidTy() && Out && Out->hasVar()) {
    Out = havocVar(F, BVM, CB, /*Tag=*/1, CB->getType(), CB, Out);
  }

  if (CB->mayWriteToMemory() && Out && Out->hasDeref()) {
    std::vector<ExprRef> Derefs;
    collectDerefNodes(Out, Derefs);

    const bool ArgMemOnly = CB->onlyAccessesArgMemory();
    const bool HavocAll = !ArgMemOnly;

    SmallVector<const Value *, 8> PtrArgs;
    if (!HavocAll) {
      for (auto &A : CB->args()) {
        if (A->getType()->isPointerTy())
          PtrArgs.push_back(A.get());
      }
    }

    struct HavocLoc {
      ExprRef Ptr;
      Type *ValTy = nullptr;
      uint64_t Tag = 0;
    };

    DenseSet<std::pair<ExprRef, Type *>> Seen;
    SmallVector<HavocLoc, 8> Locs;
    Locs.reserve(Derefs.size());

    auto dependsOnPtrArgs = [&](const ExprRef &PtrExpr) -> bool {
      if (!PtrExpr)
        return true;
      if (PtrExpr->hasBoundVar())
        return true;
      if (PtrArgs.empty())
        return false;
      SmallVector<const Value *, 8> Vars;
      collectPointerVars(PtrExpr, Vars);
      if (Vars.empty())
        return true;
      for (const Value *V : Vars) {
        if (!V || !V->getType()->isPointerTy())
          continue;
        for (const Value *PA : PtrArgs) {
          if (AA.mayAlias(V, PA))
            return true;
        }
      }
      return false;
    };

    for (const ExprRef &D : Derefs) {
      if (!D || D->Kind != ExprKind::Deref || D->Args.empty())
        continue;
      ExprRef PtrExpr = D->Args[0];
      Type *ValTy = D->DerefValueTy;
      if (!PtrExpr || !ValTy)
        continue;

      if (!HavocAll && !dependsOnPtrArgs(PtrExpr))
        continue;

      if (Seen.insert({PtrExpr, ValTy}).second) {
        uint64_t Tag =
            llvm::hash_combine(PtrExpr->Id, reinterpret_cast<uintptr_t>(ValTy));
        Locs.push_back({PtrExpr, ValTy, Tag});
      }
    }

    for (const HavocLoc &L : Locs) {
      Out = havocDerefLocation(F, BVM, AA, CB, /*Tag=*/100 + L.Tag, L.Ptr,
                               L.ValTy, Out);
    }
  }

  if (Sum == F.boolConst(true))
    return Out;
  return F.and_({Sum, Out});
}

// -----------------------------------------------------------------------------
// firstNonPhiNonDbg, edgePre, computeSafetyConditions, computeHasAsrts
// -----------------------------------------------------------------------------
Instruction *firstNonPhiNonDbg(BasicBlock &B) {
  for (Instruction &I : B) {
    if (isa<PHINode>(&I))
      continue;
    if (isa<DbgInfoIntrinsic>(&I))
      continue;
    return &I;
  }
  return B.getTerminator();
}

// Condition on edge Pred→Succ: PreAfterPhi[Succ] with PHI operands substituted
// by values from Pred (rule (1) sequencing across CFG edges).
ExprRef edgePre(const ExprFactory &F,
                const DenseMap<const BasicBlock *, ExprRef> &PreAfterPhi,
                const BasicBlock *Succ, const BasicBlock *Pred) {
  auto It = PreAfterPhi.find(Succ);
  if (It == PreAfterPhi.end())
    return F.boolConst(true);
  ExprRef Phi = It->second;
  if (!Phi || !Phi->hasVar() || Succ->empty() || !isa<PHINode>(Succ->front()))
    return Phi;

  Subst S;
  for (const PHINode &PN : Succ->phis()) {
    int Idx = PN.getBasicBlockIndex(Pred);
    if (Idx < 0)
      continue;
    if (Value *In = PN.getIncomingValue(Idx))
      S.Vars[&PN] = buildValueExpr(F, In);
  }
  if (S.Vars.empty())
    return Phi;
  return substitute(F, Phi, S);
}

// Backward analysis over the CFG (paper rules (1)–(10)). Block entries
// initialized to false (no known safe states); fixpoint grows the set. Rule
// (10): procedure analyzed with postcondition true; summary = entry condition.
FunctionSCResult computeSafetyConditions(Function &Fn, const ExprFactory &F,
                                         BoundVarManager &BVM,
                                         const LazyAliasAnalysis &AA,
                                         const SummaryEnv &Env,
                                         const HasAsrtsEnv &Has,
                                         bool RecordBeforeInst) {
  FunctionSCResult Res;

  SmallVector<BasicBlock *, 32> Blocks;
  Blocks.reserve(Fn.size());
  DenseMap<const BasicBlock *, unsigned> BlockIdx;
  BlockIdx.reserve(Fn.size());

  DenseMap<const BasicBlock *, ExprRef> PreAfterPhi;
  PreAfterPhi.reserve(Fn.size());
  const ExprRef FalseE = F.boolConst(false);
  const ExprRef TrueE = F.boolConst(true);

  for (BasicBlock &BB : Fn) {
    BlockIdx[&BB] = static_cast<unsigned>(Blocks.size());
    Blocks.push_back(&BB);
    // Conservative init (paper: analysis can terminate at any point; init to
    // false is sound).
    PreAfterPhi[&BB] = FalseE;
  }

  auto handleCall = [&](const CallBase *CB, ExprRef After) -> ExprRef {
    Function *CF = getDirectCalledFunction(*CB);
    if (CF) {
      StringRef Name = CF->getName();
      const bool IsAssumeNot = isAssumeNotFunctionName(Name);
      // Paper rule (8): assume p → Φ' = p ⇒ Φ.
      if (IsAssumeNot || isAssumeFunctionName(Name)) {
        if (CB->arg_size() >= 1) {
          ExprRef Arg0 = buildValueExpr(F, CB->getArgOperand(0));
          ExprRef Cond = asBoolExpr(F, Arg0);
          if (!Cond)
            Cond = TrueE;
          if (IsAssumeNot)
            Cond = F.not_(Cond);
          return F.implies(Cond, After);
        }
        return After;
      }
      // Paper rule (7): assert p → Φ' = p ∧ Φ.
      if (isAssertFunctionName(Name)) {
        if (CB->arg_size() >= 1) {
          ExprRef Arg0 = buildValueExpr(F, CB->getArgOperand(0));
          ExprRef Cond = asBoolExpr(F, Arg0);
          if (!Cond)
            Cond = FalseE;
          return F.and_({Cond, After});
        }
        return After;
      }
      if (isErrorFunctionName(Name))
        return FalseE;
    }
    return callTransfer(F, BVM, AA, Env, Has, CB, After);
  };

  auto computePost =
      [&](BasicBlock &BB,
          const DenseMap<const BasicBlock *, ExprRef> &CurPre) -> ExprRef {
    Instruction *Term = BB.getTerminator();
    if (!Term)
      return TrueE;

    if (isa<ReturnInst>(Term) || isa<UnreachableInst>(Term))
      // Past a terminal, there are no further assertions to satisfy.
      return TrueE;

    // Invoke/callbr are terminators with call side effects.
    if (auto *CB = dyn_cast<CallBase>(Term)) {
      SmallVector<ExprRef, 4> All;
      unsigned NumSucc = Term->getNumSuccessors();
      All.reserve(NumSucc);
      for (unsigned i = 0; i < NumSucc; ++i)
        All.push_back(edgePre(F, CurPre, Term->getSuccessor(i), &BB));
      return handleCall(CB, F.and_(All));
    }

    // Paper rule (9): if(⋆){s1}else{s2} → Φ' = Φ₁ ∧ Φ₂; we use path-sensitive
    // (Cond⇒PreT)∧(¬Cond⇒PreE).
    if (auto *Br = dyn_cast<BranchInst>(Term)) {
      if (Br->isUnconditional())
        return edgePre(F, CurPre, Br->getSuccessor(0), &BB);

      ExprRef Cond = buildValueExpr(F, Br->getCondition());
      ExprRef PreT = edgePre(F, CurPre, Br->getSuccessor(0), &BB);
      ExprRef PreE = edgePre(F, CurPre, Br->getSuccessor(1), &BB);
      return F.and_({F.implies(Cond, PreT), F.implies(F.not_(Cond), PreE)});
    }

    if (auto *Sw = dyn_cast<SwitchInst>(Term)) {
      ExprRef Cond = buildValueExpr(F, Sw->getCondition());
      ExprRef DefaultPre = edgePre(F, CurPre, Sw->getDefaultDest(), &BB);
      const bool NeedDefault = (DefaultPre != TrueE);

      SmallVector<ExprRef, 8> Conjs;
      Conjs.reserve(Sw->getNumSuccessors());
      SmallVector<ExprRef, 8> NegCases;
      if (NeedDefault)
        NegCases.reserve(Sw->getNumCases());

      for (auto &C : Sw->cases()) {
        ExprRef CaseExpr = buildValueExpr(F, C.getCaseValue());
        ExprRef CasePre = edgePre(F, CurPre, C.getCaseSuccessor(), &BB);
        if (CasePre != TrueE) {
          ExprRef Eq = F.icmp(CmpInst::ICMP_EQ, Cond, CaseExpr);
          Conjs.push_back(F.implies(Eq, CasePre));
        }
        if (NeedDefault)
          NegCases.push_back(F.icmp(CmpInst::ICMP_NE, Cond, CaseExpr));
      }

      if (NeedDefault) {
        ExprRef NoneMatch = F.and_(NegCases);
        Conjs.push_back(F.implies(NoneMatch, DefaultPre));
      }
      return F.and_(Conjs);
    }

    SmallVector<ExprRef, 4> All;
    unsigned NumSucc = Term->getNumSuccessors();
    All.reserve(NumSucc);
    for (unsigned i = 0; i < NumSucc; ++i)
      All.push_back(edgePre(F, CurPre, Term->getSuccessor(i), &BB));
    return F.and_(All);
  };

  const unsigned NumBlocks = static_cast<unsigned>(Blocks.size());
  SmallVector<uint8_t, 32> PrevChanged(NumBlocks, 1);
  SmallVector<uint8_t, 32> CurChanged(NumBlocks, 0);

  for (unsigned Iter = 0; Iter < FDTrimCFGIterations; ++Iter) {
    bool AnyChanged = false;
    DenseMap<const BasicBlock *, ExprRef> NewPre = PreAfterPhi;
    std::fill(CurChanged.begin(), CurChanged.end(), 0);

    for (unsigned BIdx = 0; BIdx < NumBlocks; ++BIdx) {
      BasicBlock &BB = *Blocks[BIdx];
      Instruction *Term = BB.getTerminator();

      if (Iter > 0) {
        bool SuccChanged = false;
        if (Term) {
          for (unsigned i = 0, e = Term->getNumSuccessors(); i < e; ++i) {
            if (PrevChanged[BlockIdx[Term->getSuccessor(i)]]) {
              SuccChanged = true;
              break;
            }
          }
        }
        if (!SuccChanged)
          continue;
      }

      ExprRef Phi = computePost(BB, PreAfterPhi);
      if (RecordBeforeInst && Term)
        Res.BeforeInst[Term] = Phi;

      if (Term) {
        for (auto It = Term->getIterator(); It != BB.begin();) {
          --It;
          Instruction *I = &*It;
          if (isa<PHINode>(I))
            break;
          if (isa<DbgInfoIntrinsic>(I)) {
            if (RecordBeforeInst)
              Res.BeforeInst[I] = Phi;
            continue;
          }

          if (auto *CB = dyn_cast<CallBase>(I)) {
            Phi = handleCall(CB, Phi);
          } else if (auto *RMW = dyn_cast<AtomicRMWInst>(I)) {
            if (Phi && Phi->hasDeref()) {
              ExprRef Ptr = buildValueExpr(F, RMW->getPointerOperand());
              Type *ValTy = RMW->getValOperand()->getType();
              uint64_t Tag = llvm::hash_combine(
                  reinterpret_cast<uintptr_t>(RMW->getPointerOperand()),
                  reinterpret_cast<uintptr_t>(ValTy));
              Phi = havocDerefLocation(F, BVM, AA, RMW, /*Tag=*/200 + Tag, Ptr,
                                       ValTy, Phi);
            }
            Phi = havocVar(F, BVM, RMW, /*Tag=*/0, RMW->getType(), RMW, Phi);
          } else if (auto *CX = dyn_cast<AtomicCmpXchgInst>(I)) {
            if (Phi && Phi->hasDeref()) {
              ExprRef Ptr = buildValueExpr(F, CX->getPointerOperand());
              Type *ValTy = CX->getCompareOperand()->getType();
              uint64_t Tag = llvm::hash_combine(
                  reinterpret_cast<uintptr_t>(CX->getPointerOperand()),
                  reinterpret_cast<uintptr_t>(ValTy));
              Phi = havocDerefLocation(F, BVM, AA, CX, /*Tag=*/200 + Tag, Ptr,
                                       ValTy, Phi);
            }
            Phi = havocVar(F, BVM, CX, /*Tag=*/0, CX->getType(), CX, Phi);
          } else if (auto *SI = dyn_cast<StoreInst>(I)) {
            Phi = storeTransfer(F, BVM, AA, I, SI, Phi);
          } else if (!I->getType()->isVoidTy()) {
            if (Phi && Phi->hasVar()) {
              ExprRef Rhs = buildRhsExpr(F, I);
              if (!Rhs) {
                Phi = havocVar(F, BVM, I, /*Tag=*/0, I->getType(), I, Phi);
              } else {
                Phi = substituteSingleVar(F, Phi, I, Rhs);
              }
            }
          }

          if (RecordBeforeInst)
            Res.BeforeInst[I] = Phi;
        }
      }

      if (PreAfterPhi[&BB] != Phi) {
        NewPre[&BB] = Phi;
        CurChanged[BIdx] = 1;
        AnyChanged = true;
      }
    }

    PreAfterPhi = std::move(NewPre);
    PrevChanged.swap(CurChanged);
    if (!AnyChanged)
      break;
  }

  Res.PreAfterPhi = std::move(PreAfterPhi);
  Res.Summary = Res.PreAfterPhi.lookup(&Fn.getEntryBlock());
  return Res;
}

// Paper Def. *Procedure summary*: hasAsrts(f) = true iff f or any (transitive)
// callee contains an assertion.
HasAsrtsEnv computeHasAsrts(Module &M) {
  HasAsrtsEnv Out;

  DenseMap<const Function *, SmallVector<const Function *, 8>> CallersOf;
  SmallVector<const Function *, 32> Worklist;

  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    if (F.getName().endswith(".fdtrim.safe")) {
      Out.HasAsrts[&F] = false;
      continue;
    }

    bool HasDirect = false;
    SmallPtrSet<const Function *, 8> SeenCallees;
    for (Instruction &I : instructions(F)) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      const Function *CF = getDirectCalledFunction(*CB);
      if (!CF) {
        if (!CB->isInlineAsm())
          HasDirect = true;
        continue;
      }
      StringRef Name = CF->getName();
      if (isErrorFunctionName(Name) || isAssertFunctionName(Name)) {
        HasDirect = true;
      } else if (!CF->isDeclaration() && !Name.endswith(".fdtrim.safe") &&
                 SeenCallees.insert(CF).second) {
        CallersOf[CF].push_back(&F);
      }
    }
    Out.HasAsrts[&F] = HasDirect;
    if (HasDirect)
      Worklist.push_back(&F);
  }

  // O(V + E) reverse-call-graph propagation.
  while (!Worklist.empty()) {
    const Function *Callee = Worklist.pop_back_val();
    auto It = CallersOf.find(Callee);
    if (It == CallersOf.end())
      continue;
    for (const Function *Caller : It->second) {
      bool &Slot = Out.HasAsrts[Caller];
      if (!Slot) {
        Slot = true;
        Worklist.push_back(Caller);
      }
    }
  }

  return Out;
}
