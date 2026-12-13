// Lower Expr (trimming-condition) formulas into LLVM IR for verifier.assume.
// Paper §6 Eliminating quantifiers: existentials from negateForTrimming are
// eliminated by QE or nondet witnesses; remaining quantifiers → "true" (no
// pruning).
#include "Verification/Transform/FailureDirectedTrimming/FailureDirectedTrimmingImpl.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

using namespace llvm;

// Trimming condition must remain a necessary condition for failure; if we
// cannot represent it (e.g. unresolved quantifiers), produce "true" to avoid
// unsound pruning.

namespace {

enum class DerefModeKind : uint8_t { UF, Load, Nondet };

static DerefModeKind getDerefMode() {
  if (FDTrimDerefMode == "nondet")
    return DerefModeKind::Nondet;
  if (FDTrimDerefMode == "load")
    return DerefModeKind::Load;
  return DerefModeKind::UF;
}

static Value *codegenValueImpl(const ExprFactory &F, ExprRef E, IRBuilder<> &B,
                               DenseMap<uint32_t, Value *> &BoundVals,
                               Module &M, NondetFactory &Nondet,
                               DerefUFFactory &DerefUF,
                               DerefModeKind DerefMode,
                               DenseMap<const Expr *, Value *> &Memo) {
  if (!E)
    return nullptr;

  const bool Cacheable =
      !(E->Kind == ExprKind::Deref && DerefMode == DerefModeKind::Nondet);
  if (Cacheable) {
    auto It = Memo.find(E);
    if (It != Memo.end())
      return It->second;
  }

  auto rec = [&](ExprRef Sub) {
    return codegenValueImpl(F, Sub, B, BoundVals, M, Nondet, DerefUF, DerefMode,
                            Memo);
  };

  Value *Out = nullptr;
  switch (E->Kind) {
  case ExprKind::BoolConst:
    Out = ConstantInt::get(Type::getInt1Ty(M.getContext()), E->BoolVal);
    break;
  case ExprKind::IntConst:
    Out = ConstantInt::get(cast<IntegerType>(E->Ty), E->IntVal);
    break;
  case ExprKind::Var:
    Out = const_cast<Value *>(E->VarVal);
    break;
  case ExprKind::BoundVar: {
    auto It = BoundVals.find(E->BoundId);
    if (It != BoundVals.end()) {
      Out = It->second;
    } else {
      Out = Nondet.nondet(B, E->Ty);
      BoundVals.try_emplace(E->BoundId, Out);
    }
    break;
  }
  case ExprKind::Not:
    Out = B.CreateNot(rec(E->Args[0]));
    break;
  case ExprKind::And: {
    Value *Acc = ConstantInt::getTrue(M.getContext());
    for (ExprRef C : E->Args) {
      Value *V = rec(C);
      if (auto *CI = dyn_cast<ConstantInt>(V)) {
        if (CI->isZero()) {
          Acc = CI;
          break;
        }
        continue;
      }
      Acc = B.CreateAnd(Acc, V);
    }
    Out = Acc;
    break;
  }
  case ExprKind::Or: {
    Value *Acc = ConstantInt::getFalse(M.getContext());
    for (ExprRef C : E->Args) {
      Value *V = rec(C);
      if (auto *CI = dyn_cast<ConstantInt>(V)) {
        if (CI->isOne()) {
          Acc = CI;
          break;
        }
        continue;
      }
      Acc = B.CreateOr(Acc, V);
    }
    Out = Acc;
    break;
  }
  case ExprKind::Add:
    Out = B.CreateAdd(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::Sub:
    Out = B.CreateSub(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::Mul:
    Out = B.CreateMul(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::BAnd:
    Out = B.CreateAnd(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::BOr:
    Out = B.CreateOr(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::BXor:
    Out = B.CreateXor(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::Shl:
    Out = B.CreateShl(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::LShr:
    Out = B.CreateLShr(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::AShr:
    Out = B.CreateAShr(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::UDiv:
    Out = B.CreateUDiv(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::SDiv:
    Out = B.CreateSDiv(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::URem:
    Out = B.CreateURem(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::SRem:
    Out = B.CreateSRem(rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::ICmp:
    Out = B.CreateICmp(E->Pred, rec(E->Args[0]), rec(E->Args[1]));
    break;
  case ExprKind::Select: {
    Value *Cond = rec(E->Args[0]);
    Value *T = rec(E->Args[1]);
    Value *Fv = rec(E->Args[2]);
    if (!Cond || !Cond->getType()->isIntegerTy(1))
      Cond = ConstantInt::getTrue(M.getContext());
    Out = B.CreateSelect(Cond, T, Fv);
    break;
  }
  case ExprKind::Deref: {
    Value *Ptr = rec(E->Args[0]);
    Type *ValTy = E->DerefValueTy;
    if (!Ptr->getType()->isPointerTy() || DerefMode == DerefModeKind::Nondet) {
      Out = Nondet.nondet(B, ValTy);
      break;
    }
    if (DerefMode == DerefModeKind::Load) {
      PointerType *ExpectedPtrTy = ValTy->getPointerTo();
      if (Ptr->getType() != ExpectedPtrTy)
        Ptr = B.CreateBitCast(Ptr, ExpectedPtrTy);
      Out = B.CreateLoad(ValTy, Ptr);
      break;
    }
    auto *PT = cast<PointerType>(Ptr->getType());
    unsigned AS = PT->getAddressSpace();
    Type *I8PtrTy = Type::getInt8PtrTy(M.getContext(), AS);
    if (Ptr->getType() != I8PtrTy)
      Ptr = B.CreateBitCast(Ptr, I8PtrTy);
    FunctionCallee Drf = DerefUF.get(ValTy, AS);
    Out = B.CreateCall(Drf, Ptr);
    break;
  }
  case ExprKind::Cast: {
    Value *Src = rec(E->Args[0]);
    switch (E->CastOp) {
    case Instruction::Trunc:
      Out = B.CreateTrunc(Src, E->Ty);
      break;
    case Instruction::ZExt:
      Out = B.CreateZExt(Src, E->Ty);
      break;
    case Instruction::SExt:
      Out = B.CreateSExt(Src, E->Ty);
      break;
    case Instruction::BitCast:
      Out = B.CreateBitCast(Src, E->Ty);
      break;
    case Instruction::PtrToInt:
      Out = B.CreatePtrToInt(Src, E->Ty);
      break;
    case Instruction::IntToPtr:
      Out = B.CreateIntToPtr(Src, E->Ty);
      break;
    default:
      Out = Nondet.nondet(B, E->Ty);
      break;
    }
    break;
  }
  case ExprKind::Gep: {
    Value *Base = rec(E->Args[0]);
    if (!Base->getType()->isPointerTy()) {
      Out = Nondet.nondet(B, E->Ty);
      break;
    }
    SmallVector<Value *, 8> Idxs;
    Idxs.reserve(E->Args.size() - 1);
    for (size_t i = 1; i < E->Args.size(); ++i)
      Idxs.push_back(rec(E->Args[i]));
    if (E->GepInBounds)
      Out = B.CreateInBoundsGEP(E->GepSourceEltTy, Base, Idxs);
    else
      Out = B.CreateGEP(E->GepSourceEltTy, Base, Idxs);
    break;
  }
  case ExprKind::Forall:
  case ExprKind::Exists:
    Out = ConstantInt::getTrue(M.getContext());
    break;
  }

  if (Cacheable && Out)
    Memo.try_emplace(E, Out);
  return Out;
}

// Single-pass memoized elimination of Exists quantifiers: strips Exists binders
// and binds their IDs in BoundVals directly so codegenValue resolves BoundVar
// nodes in O(|DAG|) instead of O(k * |DAG|) repeated substitutions.
static ExprRef stripExistsImpl(const ExprFactory &F, ExprRef E, IRBuilder<> &B,
                               NondetFactory &Nondet,
                               DenseMap<uint32_t, Value *> &BoundVals,
                               DenseMap<const Expr *, ExprRef> &Memo) {
  if (!E || !E->hasExists())
    return E;

  auto It = Memo.find(E);
  if (It != Memo.end())
    return It->second;

  ExprRef Out = E;
  if (E->Kind == ExprKind::Exists) {
    ExprRef Cur = E;
    while (Cur && Cur->Kind == ExprKind::Exists) {
      if (!BoundVals.count(Cur->BoundId))
        BoundVals.try_emplace(Cur->BoundId,
                              Nondet.nondet(B, Cur->DerefValueTy));
      Cur = Cur->Args[0];
    }
    Out = stripExistsImpl(F, Cur, B, Nondet, BoundVals, Memo);
  } else if (E->Kind == ExprKind::Forall) {
    // Do not recurse into Forall bodies (Forall conservatively lowers to true).
    Out = E;
  } else if (!E->Args.empty()) {
    SmallVector<ExprRef, 4> Kids;
    Kids.reserve(E->Args.size());
    bool AnyChanged = false;
    for (ExprRef C : E->Args) {
      ExprRef NC = stripExistsImpl(F, C, B, Nondet, BoundVals, Memo);
      if (NC != C)
        AnyChanged = true;
      Kids.push_back(NC);
    }
    if (AnyChanged) {
      switch (E->Kind) {
      case ExprKind::Not:
        Out = F.not_(Kids[0]);
        break;
      case ExprKind::And:
        Out = F.and_(Kids);
        break;
      case ExprKind::Or:
        Out = F.or_(Kids);
        break;
      case ExprKind::Add:
        Out = F.add(Kids[0], Kids[1]);
        break;
      case ExprKind::Sub:
        Out = F.sub(Kids[0], Kids[1]);
        break;
      case ExprKind::Mul:
        Out = F.mul(Kids[0], Kids[1]);
        break;
      case ExprKind::BAnd:
        Out = F.band(Kids[0], Kids[1]);
        break;
      case ExprKind::BOr:
        Out = F.bor(Kids[0], Kids[1]);
        break;
      case ExprKind::BXor:
        Out = F.bxor(Kids[0], Kids[1]);
        break;
      case ExprKind::Shl:
        Out = F.shl(Kids[0], Kids[1]);
        break;
      case ExprKind::LShr:
        Out = F.lshr(Kids[0], Kids[1]);
        break;
      case ExprKind::AShr:
        Out = F.ashr(Kids[0], Kids[1]);
        break;
      case ExprKind::UDiv:
        Out = F.udiv(Kids[0], Kids[1]);
        break;
      case ExprKind::SDiv:
        Out = F.sdiv(Kids[0], Kids[1]);
        break;
      case ExprKind::URem:
        Out = F.urem(Kids[0], Kids[1]);
        break;
      case ExprKind::SRem:
        Out = F.srem(Kids[0], Kids[1]);
        break;
      case ExprKind::ICmp:
        Out = F.icmp(E->Pred, Kids[0], Kids[1]);
        break;
      case ExprKind::Select:
        Out = F.select(Kids[0], Kids[1], Kids[2]);
        break;
      case ExprKind::Deref:
        Out = F.deref(Kids[0], E->DerefValueTy);
        break;
      case ExprKind::Cast:
        Out = F.cast(E->CastOp, E->Ty, Kids[0]);
        break;
      case ExprKind::Gep:
        Out = F.gep(E->GepSourceEltTy, E->GepInBounds, Kids[0],
                    makeArrayRef(Kids).slice(1), E->Ty);
        break;
      default:
        break;
      }
    }
  }

  Memo.try_emplace(E, Out);
  return Out;
}

} // namespace

Value *codegenValue(const ExprFactory &F, const ExprRef &E, IRBuilder<> &B,
                    DenseMap<uint32_t, Value *> &BoundVals, Module &M,
                    NondetFactory &Nondet, DerefUFFactory &DerefUF) {
  if (!E)
    return nullptr;
  DenseMap<const Expr *, Value *> Memo;
  return codegenValueImpl(F, E, B, BoundVals, M, Nondet, DerefUF,
                          getDerefMode(), Memo);
}

ExprRef eliminateExistsByNondet(const ExprFactory &F, const ExprRef &E,
                                IRBuilder<> &B, Module & /*M*/,
                                NondetFactory &Nondet,
                                DenseMap<uint32_t, Value *> &BoundVals) {
  if (!E || !E->hasExists())
    return E;
  DenseMap<const Expr *, ExprRef> Memo;
  return stripExistsImpl(F, E, B, Nondet, BoundVals, Memo);
}
