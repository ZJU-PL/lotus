// Optional quantifier elimination for trimming conditions (paper §6 Eliminating
// quantifiers). Negation of safety conditions yields ∃ from ∀ (havoc); Z3 QE
// eliminates existentials to reduce nondeterminism in inserted assume
// conditions.
#include "Verification/Transform/FailureDirectedTrimming/FailureDirectedTrimmingImpl.h"

#include <stdexcept>
#include <unordered_map>

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <z3++.h>

using namespace llvm;

// Z3-based QE: eliminate exists binders from trimming conditions (paper §6,
// first alternative).

namespace {

enum class Z3IntSemanticsKind { BV, Math };

static Z3IntSemanticsKind getZ3IntSemantics() {
  if (FDTrimIntSemantics == "math")
    return Z3IntSemanticsKind::Math;
  return Z3IntSemanticsKind::BV;
}

struct Z3UFInfo {
  enum class Kind { Drf, Cast, Gep };
  Kind K = Kind::Drf;
  Type *RetTy = nullptr;
  Instruction::CastOps CastOp = Instruction::BitCast;
  Type *CastDstTy = nullptr;
  Type *GepSourceEltTy = nullptr;
  bool GepInBounds = false;
  Type *GepResultTy = nullptr;
  unsigned GepNumIdx = 0;
};

struct Z3QESession {
  const ExprFactory &F;
  Module &M;
  z3::context Ctx;
  z3::sort PtrSort;
  Z3IntSemanticsKind IntSem;
  z3::tactic QETactic;

  // Persistent pools and maps reused across QE queries in the same module.
  std::vector<z3::expr> ClosedPool;
  DenseMap<const Expr *, uint32_t> ClosedMemo;

  std::vector<z3::expr> VarPool;
  DenseMap<const Value *, uint32_t> ValueToZ3Idx;
  DenseMap<Z3_symbol, ExprRef> SymToExpr;

  std::vector<z3::func_decl> DeclPool;
  DenseMap<Type *, uint32_t> DrfDeclIdx;
  DenseMap<std::pair<unsigned, Type *>, uint32_t> MathBinOpDeclIdx;
  DenseMap<std::pair<unsigned, std::pair<Type *, Type *>>, uint32_t>
      CastDeclIdx;
  StringMap<uint32_t> GepDeclIdx;
  DenseMap<Z3_symbol, Z3UFInfo> UFInfoBySym;

  DenseMap<ExprRef, ExprRef> QECache;

  // Per-query bound-variable state (cleared after each run()).
  std::vector<z3::expr> BoundPool;
  DenseMap<const Expr *, uint32_t> BoundMemo;
  DenseMap<uint32_t, uint32_t> BoundConsts;
  unsigned ShadowDepth = 0;
  unsigned NextVarId = 0;

  Z3QESession(const ExprFactory &EF, Module &Mod, Z3IntSemanticsKind S)
      : F(EF), M(Mod), Ctx(), PtrSort(Ctx.uninterpreted_sort("Ptr")), IntSem(S),
        QETactic(z3::try_for(z3::tactic(Ctx, "qe"), FDTrimQETTimeoutMs)) {}

  z3::sort sortOf(Type *Ty) {
    if (!Ty)
      throw std::runtime_error("null type");
    if (Ty->isIntegerTy(1))
      return Ctx.bool_sort();
    if (auto *IT = dyn_cast<IntegerType>(Ty)) {
      if (IntSem == Z3IntSemanticsKind::Math)
        return Ctx.int_sort();
      return Ctx.bv_sort(IT->getBitWidth());
    }
    if (Ty->isPointerTy())
      return PtrSort;
    throw std::runtime_error("unsupported sort");
  }

  z3::expr mkNumeral(const APInt &V, Type *Ty) {
    auto *IT = dyn_cast_or_null<IntegerType>(Ty);
    if (!IT)
      throw std::runtime_error("unsupported numeral");
    unsigned W = IT->getBitWidth();
    if (W <= 64) {
      if (IntSem == Z3IntSemanticsKind::Math) {
        return z3::to_expr(Ctx, Z3_mk_int64(Ctx, V.getSExtValue(),
                                            Ctx.int_sort()));
      }
      return z3::to_expr(Ctx, Z3_mk_unsigned_int64(Ctx, V.getZExtValue(),
                                                   Ctx.bv_sort(W)));
    }
    SmallString<64> S;
    V.toStringSigned(S);
    if (IntSem == Z3IntSemanticsKind::Math)
      return Ctx.int_val(S.c_str());
    return Ctx.bv_val(S.c_str(), W);
  }

  const z3::expr &varForValue(const Value *V) {
    if (!V)
      throw std::runtime_error("null value");
    auto It = ValueToZ3Idx.find(V);
    if (It != ValueToZ3Idx.end())
      return VarPool[It->second];

    SmallString<32> Name;
    raw_svector_ostream OS(Name);
    OS << 'v' << NextVarId++;
    Z3_symbol Sym = Z3_mk_string_symbol(Ctx, Name.c_str());
    z3::sort S = sortOf(V->getType());
    z3::expr C = z3::to_expr(Ctx, Z3_mk_const(Ctx, Sym, S));

    uint32_t Idx = static_cast<uint32_t>(VarPool.size());
    VarPool.push_back(C);
    ValueToZ3Idx.try_emplace(V, Idx);
    SymToExpr.try_emplace(Sym, F.var(V));
    return VarPool[Idx];
  }

  uint32_t registerUF(StringRef Name, z3::sort Ret, ArrayRef<z3::sort> Args,
                      const Z3UFInfo &Info) {
    SmallString<64> NameBuf(Name);
    Z3_symbol Sym = Z3_mk_string_symbol(Ctx, NameBuf.c_str());
    SmallVector<Z3_sort, 8> RawArgs;
    RawArgs.reserve(Args.size());
    for (const z3::sort &S : Args)
      RawArgs.push_back(S);
    Z3_func_decl RawD =
        Z3_mk_func_decl(Ctx, Sym, static_cast<unsigned>(RawArgs.size()),
                        RawArgs.data(), Ret);
    z3::func_decl D(Ctx, RawD);

    uint32_t Idx = static_cast<uint32_t>(DeclPool.size());
    DeclPool.push_back(D);
    UFInfoBySym.try_emplace(Sym, Info);
    return Idx;
  }

  const z3::func_decl &getDrfDecl(Type *RetTy) {
    auto It = DrfDeclIdx.find(RetTy);
    if (It != DrfDeclIdx.end())
      return DeclPool[It->second];
    SmallString<48> Name;
    raw_svector_ostream OS(Name);
    OS << "fdtrim.drf." << DrfDeclIdx.size();
    Z3UFInfo Info;
    Info.K = Z3UFInfo::Kind::Drf;
    Info.RetTy = RetTy;
    z3::sort ArgSorts[1] = {PtrSort};
    uint32_t Idx = registerUF(Name, sortOf(RetTy), ArgSorts, Info);
    DrfDeclIdx.try_emplace(RetTy, Idx);
    return DeclPool[Idx];
  }

  const z3::func_decl &getMathBinOpDecl(ExprKind K, Type *Ty) {
    std::pair<unsigned, Type *> Key{static_cast<unsigned>(K), Ty};
    auto It = MathBinOpDeclIdx.find(Key);
    if (It != MathBinOpDeclIdx.end())
      return DeclPool[It->second];
    SmallString<48> Name;
    raw_svector_ostream OS(Name);
    OS << "fdtrim.mathbin." << static_cast<unsigned>(K) << '.'
       << MathBinOpDeclIdx.size();
    Z3UFInfo Info;
    Info.K = Z3UFInfo::Kind::Cast; // UF is never decoded in math mode
    z3::sort S = sortOf(Ty);
    z3::sort ArgSorts[2] = {S, S};
    uint32_t Idx = registerUF(Name, S, ArgSorts, Info);
    MathBinOpDeclIdx.try_emplace(Key, Idx);
    return DeclPool[Idx];
  }

  const z3::func_decl &getCastDecl(Instruction::CastOps Op, Type *DstTy,
                                   Type *SrcTy) {
    std::pair<unsigned, std::pair<Type *, Type *>> Key{
        static_cast<unsigned>(Op), {DstTy, SrcTy}};
    auto It = CastDeclIdx.find(Key);
    if (It != CastDeclIdx.end())
      return DeclPool[It->second];
    SmallString<48> Name;
    raw_svector_ostream OS(Name);
    OS << "fdtrim.cast." << static_cast<unsigned>(Op) << '.'
       << CastDeclIdx.size();
    Z3UFInfo Info;
    Info.K = Z3UFInfo::Kind::Cast;
    Info.RetTy = DstTy;
    Info.CastOp = Op;
    Info.CastDstTy = DstTy;
    z3::sort ArgSorts[1] = {sortOf(SrcTy)};
    uint32_t Idx = registerUF(Name, sortOf(DstTy), ArgSorts, Info);
    CastDeclIdx.try_emplace(Key, Idx);
    return DeclPool[Idx];
  }

  const z3::func_decl &getGepDecl(const Expr *E) {
    SmallString<96> Key;
    raw_svector_ostream OS(Key);
    OS << "fdtrim.gep." << reinterpret_cast<uintptr_t>(E->GepSourceEltTy) << '.'
       << reinterpret_cast<uintptr_t>(E->Ty) << '.' << E->GepInBounds << '.'
       << E->Args.size();
    for (ExprRef A : E->Args)
      OS << '.' << reinterpret_cast<uintptr_t>(A->Ty);
    auto It = GepDeclIdx.find(Key);
    if (It != GepDeclIdx.end())
      return DeclPool[It->second];

    Z3UFInfo Info;
    Info.K = Z3UFInfo::Kind::Gep;
    Info.RetTy = E->Ty;
    Info.GepSourceEltTy = E->GepSourceEltTy;
    Info.GepInBounds = E->GepInBounds;
    Info.GepResultTy = E->Ty;
    Info.GepNumIdx = static_cast<unsigned>(E->Args.size() - 1);
    SmallVector<z3::sort, 8> ArgSorts;
    ArgSorts.reserve(E->Args.size());
    for (ExprRef A : E->Args)
      ArgSorts.push_back(sortOf(A->Ty));

    uint32_t Idx = registerUF(Key, PtrSort, ArgSorts, Info);
    GepDeclIdx.try_emplace(Key, Idx);
    return DeclPool[Idx];
  }

  z3::expr mkBitwiseOrDivOp(const Expr *E,
                            Z3_ast (*BVFn)(Z3_context, Z3_ast, Z3_ast)) {
    z3::expr A = toZ3(E->Args[0]);
    z3::expr B = toZ3(E->Args[1]);
    if (IntSem == Z3IntSemanticsKind::Math) {
      const z3::func_decl &D = getMathBinOpDecl(E->Kind, E->Ty);
      return D(A, B);
    }
    return z3::to_expr(Ctx, BVFn(Ctx, A, B));
  }

  z3::expr toZ3(const ExprRef &E) {
    if (!E)
      throw std::runtime_error("null expr");

    const bool IsClosed = !E->hasBoundVar();
    if (IsClosed) {
      auto It = ClosedMemo.find(E);
      if (It != ClosedMemo.end())
        return ClosedPool[It->second];
    } else if (ShadowDepth == 0) {
      auto It = BoundMemo.find(E);
      if (It != BoundMemo.end())
        return BoundPool[It->second];
    }

    z3::expr Out = Ctx.bool_val(true);
    switch (E->Kind) {
    case ExprKind::BoolConst:
      Out = Ctx.bool_val(E->BoolVal);
      break;
    case ExprKind::IntConst:
      Out = mkNumeral(E->IntVal, E->Ty);
      break;
    case ExprKind::Var:
      Out = varForValue(E->VarVal);
      break;
    case ExprKind::BoundVar: {
      auto BI = BoundConsts.find(E->BoundId);
      if (BI == BoundConsts.end())
        throw std::runtime_error("unbound bound-var");
      Out = BoundPool[BI->second];
      break;
    }
    case ExprKind::Not:
      Out = !toZ3(E->Args[0]);
      break;
    case ExprKind::And: {
      if (E->Args.empty()) {
        Out = Ctx.bool_val(true);
      } else if (E->Args.size() == 1) {
        Out = toZ3(E->Args[0]);
      } else {
        z3::expr_vector Kids(Ctx);
        for (ExprRef C : E->Args)
          Kids.push_back(toZ3(C));
        Out = z3::mk_and(Kids);
      }
      break;
    }
    case ExprKind::Or: {
      if (E->Args.empty()) {
        Out = Ctx.bool_val(false);
      } else if (E->Args.size() == 1) {
        Out = toZ3(E->Args[0]);
      } else {
        z3::expr_vector Kids(Ctx);
        for (ExprRef C : E->Args)
          Kids.push_back(toZ3(C));
        Out = z3::mk_or(Kids);
      }
      break;
    }
    case ExprKind::Add:
      Out = toZ3(E->Args[0]) + toZ3(E->Args[1]);
      break;
    case ExprKind::Sub:
      Out = toZ3(E->Args[0]) - toZ3(E->Args[1]);
      break;
    case ExprKind::Mul:
      Out = toZ3(E->Args[0]) * toZ3(E->Args[1]);
      break;
    case ExprKind::BAnd:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvand);
      break;
    case ExprKind::BOr:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvor);
      break;
    case ExprKind::BXor:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvxor);
      break;
    case ExprKind::Shl:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvshl);
      break;
    case ExprKind::LShr:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvlshr);
      break;
    case ExprKind::AShr:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvashr);
      break;
    case ExprKind::UDiv:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvudiv);
      break;
    case ExprKind::SDiv:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvsdiv);
      break;
    case ExprKind::URem:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvurem);
      break;
    case ExprKind::SRem:
      Out = mkBitwiseOrDivOp(E, Z3_mk_bvsrem);
      break;
    case ExprKind::ICmp: {
      z3::expr A = toZ3(E->Args[0]);
      z3::expr B = toZ3(E->Args[1]);
      if (E->Args[0]->Ty && E->Args[0]->Ty->isPointerTy()) {
        if (E->Pred == CmpInst::ICMP_EQ)
          Out = (A == B);
        else if (E->Pred == CmpInst::ICMP_NE)
          Out = (A != B);
        else
          throw std::runtime_error("unsupported pointer icmp");
        break;
      }
      if (IntSem == Z3IntSemanticsKind::Math) {
        switch (E->Pred) {
        case CmpInst::ICMP_EQ:
          Out = (A == B);
          break;
        case CmpInst::ICMP_NE:
          Out = (A != B);
          break;
        case CmpInst::ICMP_SLT:
        case CmpInst::ICMP_ULT:
          Out = (A < B);
          break;
        case CmpInst::ICMP_SLE:
        case CmpInst::ICMP_ULE:
          Out = (A <= B);
          break;
        case CmpInst::ICMP_SGT:
        case CmpInst::ICMP_UGT:
          Out = (A > B);
          break;
        case CmpInst::ICMP_SGE:
        case CmpInst::ICMP_UGE:
          Out = (A >= B);
          break;
        default:
          throw std::runtime_error("unsupported icmp");
        }
        break;
      }
      switch (E->Pred) {
      case CmpInst::ICMP_EQ:
        Out = (A == B);
        break;
      case CmpInst::ICMP_NE:
        Out = (A != B);
        break;
      case CmpInst::ICMP_ULT:
        Out = z3::to_expr(Ctx, Z3_mk_bvult(Ctx, A, B));
        break;
      case CmpInst::ICMP_ULE:
        Out = z3::to_expr(Ctx, Z3_mk_bvule(Ctx, A, B));
        break;
      case CmpInst::ICMP_UGT:
        Out = z3::to_expr(Ctx, Z3_mk_bvugt(Ctx, A, B));
        break;
      case CmpInst::ICMP_UGE:
        Out = z3::to_expr(Ctx, Z3_mk_bvuge(Ctx, A, B));
        break;
      case CmpInst::ICMP_SLT:
        Out = z3::to_expr(Ctx, Z3_mk_bvslt(Ctx, A, B));
        break;
      case CmpInst::ICMP_SLE:
        Out = z3::to_expr(Ctx, Z3_mk_bvsle(Ctx, A, B));
        break;
      case CmpInst::ICMP_SGT:
        Out = z3::to_expr(Ctx, Z3_mk_bvsgt(Ctx, A, B));
        break;
      case CmpInst::ICMP_SGE:
        Out = z3::to_expr(Ctx, Z3_mk_bvsge(Ctx, A, B));
        break;
      default:
        throw std::runtime_error("unsupported bv icmp");
      }
      break;
    }
    case ExprKind::Select: {
      z3::expr Cond = toZ3(E->Args[0]);
      z3::expr T = toZ3(E->Args[1]);
      z3::expr Fv = toZ3(E->Args[2]);
      Out = z3::ite(Cond, T, Fv);
      break;
    }
    case ExprKind::Deref: {
      const z3::func_decl &D = getDrfDecl(E->DerefValueTy);
      Out = D(toZ3(E->Args[0]));
      break;
    }
    case ExprKind::Cast: {
      const z3::func_decl &D =
          getCastDecl(E->CastOp, E->Ty, E->Args[0]->Ty);
      Out = D(toZ3(E->Args[0]));
      break;
    }
    case ExprKind::Gep: {
      const z3::func_decl &D = getGepDecl(E);
      z3::expr_vector Args(Ctx);
      for (ExprRef A : E->Args)
        Args.push_back(toZ3(A));
      Out = D(Args);
      break;
    }
    case ExprKind::Forall:
    case ExprKind::Exists: {
      // Batch consecutive quantifiers of the same kind into a single Z3
      // quantifier node.
      ExprKind QKind = E->Kind;
      struct SavedBinding {
        uint32_t Id;
        bool HadOld;
        uint32_t OldIdx;
      };
      SmallVector<SavedBinding, 4> Saved;
      z3::expr_vector Vars(Ctx);
      ExprRef Cur = E;
      while (Cur && Cur->Kind == QKind) {
        if (!Saved.empty() && BoundConsts.count(Cur->BoundId))
          break;
        SmallString<32> Name;
        raw_svector_ostream OS(Name);
        OS << 'b' << Cur->BoundId;
        z3::expr BV = Ctx.constant(Name.c_str(), sortOf(Cur->DerefValueTy));
        Vars.push_back(BV);

        uint32_t NewIdx = static_cast<uint32_t>(BoundPool.size());
        BoundPool.push_back(BV);

        auto BI = BoundConsts.find(Cur->BoundId);
        bool HadOld = (BI != BoundConsts.end());
        uint32_t OldIdx = HadOld ? BI->second : 0;
        if (HadOld) {
          ++ShadowDepth;
          BI->second = NewIdx;
        } else {
          BoundConsts.try_emplace(Cur->BoundId, NewIdx);
        }
        Saved.push_back({Cur->BoundId, HadOld, OldIdx});
        Cur = Cur->Args[0];
      }

      z3::expr Body = toZ3(Cur);

      for (auto RIt = Saved.rbegin(), REnd = Saved.rend(); RIt != REnd; ++RIt) {
        if (RIt->HadOld) {
          BoundConsts[RIt->Id] = RIt->OldIdx;
          --ShadowDepth;
        } else {
          BoundConsts.erase(RIt->Id);
        }
      }

      Out = (QKind == ExprKind::Forall) ? z3::forall(Vars, Body)
                                        : z3::exists(Vars, Body);
      break;
    }
    }

    if (IsClosed) {
      uint32_t Idx = static_cast<uint32_t>(ClosedPool.size());
      ClosedPool.push_back(Out);
      ClosedMemo.try_emplace(E, Idx);
    } else if (ShadowDepth == 0) {
      uint32_t Idx = static_cast<uint32_t>(BoundPool.size());
      BoundPool.push_back(Out);
      BoundMemo.try_emplace(E, Idx);
    }
    return Out;
  }

  ExprRef ptrIcmp(CmpInst::Predicate Pred, ExprRef A, ExprRef B) {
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

  ExprRef fromZ3Impl(const z3::expr &E, DenseMap<Z3_ast, ExprRef> &Memo) {
    Z3_ast Raw = static_cast<Z3_ast>(E);
    auto MIt = Memo.find(Raw);
    if (MIt != Memo.end())
      return MIt->second;

    if (E.is_true())
      return F.boolConst(true);
    if (E.is_false())
      return F.boolConst(false);

    Z3_ast_kind AK = Z3_get_ast_kind(Ctx, Raw);
    if (AK == Z3_NUMERAL_AST) {
      Z3_sort S = Z3_get_sort(Ctx, Raw);
      if (Z3_get_sort_kind(Ctx, S) != Z3_BV_SORT)
        throw std::runtime_error("unexpected numeral sort");
      unsigned W = Z3_get_bv_sort_size(Ctx, S);
      IntegerType *IT = IntegerType::get(F.Ctx, W);
      ExprRef Res = nullptr;
      uint64_t UVal = 0;
      if (W <= 64 && Z3_get_numeral_uint64(Ctx, Raw, &UVal)) {
        Res = F.intConst(APInt(W, UVal), IT);
      } else {
        const char *Num = Z3_get_numeral_string(Ctx, Raw);
        if (!Num)
          throw std::runtime_error("numeral string missing");
        Res = F.intConst(APInt(W, StringRef(Num), 10), IT);
      }
      Memo.try_emplace(Raw, Res);
      return Res;
    }

    if (AK != Z3_APP_AST)
      throw std::runtime_error("unsupported ast kind");

    z3::func_decl D = E.decl();
    Z3_decl_kind DK = static_cast<Z3_decl_kind>(Z3_get_decl_kind(Ctx, D));
    Z3_symbol Sym = Z3_get_decl_name(Ctx, D);
    unsigned NumArgs = E.num_args();

    if (NumArgs == 0 && DK == Z3_OP_UNINTERPRETED) {
      auto It = SymToExpr.find(Sym);
      if (It != SymToExpr.end()) {
        Memo.try_emplace(Raw, It->second);
        return It->second;
      }
      throw std::runtime_error("unknown const");
    }

    auto arg = [&](unsigned i) { return fromZ3Impl(E.arg(i), Memo); };
    ExprRef Res = nullptr;

    switch (DK) {
    case Z3_OP_NOT:
      Res = F.not_(arg(0));
      break;
    case Z3_OP_AND: {
      SmallVector<ExprRef, 8> Kids;
      Kids.reserve(NumArgs);
      for (unsigned i = 0; i < NumArgs; ++i)
        Kids.push_back(arg(i));
      Res = F.and_(Kids);
      break;
    }
    case Z3_OP_OR: {
      SmallVector<ExprRef, 8> Kids;
      Kids.reserve(NumArgs);
      for (unsigned i = 0; i < NumArgs; ++i)
        Kids.push_back(arg(i));
      Res = F.or_(Kids);
      break;
    }
    case Z3_OP_EQ: {
      ExprRef A = arg(0);
      ExprRef B = arg(1);
      if (A && A->Ty && A->Ty->isPointerTy())
        Res = ptrIcmp(CmpInst::ICMP_EQ, A, B);
      else
        Res = F.icmp(CmpInst::ICMP_EQ, A, B);
      break;
    }
    case Z3_OP_DISTINCT: {
      if (NumArgs != 2)
        throw std::runtime_error("distinct arity");
      ExprRef A = arg(0);
      ExprRef B = arg(1);
      if (A && A->Ty && A->Ty->isPointerTy())
        Res = ptrIcmp(CmpInst::ICMP_NE, A, B);
      else
        Res = F.icmp(CmpInst::ICMP_NE, A, B);
      break;
    }
    case Z3_OP_BADD:
    case Z3_OP_ADD: {
      if (NumArgs < 2)
        throw std::runtime_error("add arity");
      Res = arg(0);
      for (unsigned i = 1; i < NumArgs; ++i)
        Res = F.add(Res, arg(i));
      break;
    }
    case Z3_OP_BSUB:
    case Z3_OP_SUB:
      Res = F.sub(arg(0), arg(1));
      break;
    case Z3_OP_BMUL:
    case Z3_OP_MUL: {
      if (NumArgs < 2)
        throw std::runtime_error("mul arity");
      Res = arg(0);
      for (unsigned i = 1; i < NumArgs; ++i)
        Res = F.mul(Res, arg(i));
      break;
    }
    case Z3_OP_BAND: {
      if (NumArgs < 2)
        throw std::runtime_error("band arity");
      Res = arg(0);
      for (unsigned i = 1; i < NumArgs; ++i)
        Res = F.band(Res, arg(i));
      break;
    }
    case Z3_OP_BOR: {
      if (NumArgs < 2)
        throw std::runtime_error("bor arity");
      Res = arg(0);
      for (unsigned i = 1; i < NumArgs; ++i)
        Res = F.bor(Res, arg(i));
      break;
    }
    case Z3_OP_BXOR: {
      if (NumArgs < 2)
        throw std::runtime_error("bxor arity");
      Res = arg(0);
      for (unsigned i = 1; i < NumArgs; ++i)
        Res = F.bxor(Res, arg(i));
      break;
    }
    case Z3_OP_BSHL:
      Res = F.shl(arg(0), arg(1));
      break;
    case Z3_OP_BLSHR:
      Res = F.lshr(arg(0), arg(1));
      break;
    case Z3_OP_BASHR:
      Res = F.ashr(arg(0), arg(1));
      break;
    case Z3_OP_BUDIV:
      Res = F.udiv(arg(0), arg(1));
      break;
    case Z3_OP_BSDIV:
      Res = F.sdiv(arg(0), arg(1));
      break;
    case Z3_OP_BUREM:
      Res = F.urem(arg(0), arg(1));
      break;
    case Z3_OP_BSREM:
      Res = F.srem(arg(0), arg(1));
      break;
    case Z3_OP_ULT:
      Res = F.icmp(CmpInst::ICMP_ULT, arg(0), arg(1));
      break;
    case Z3_OP_ULEQ:
      Res = F.icmp(CmpInst::ICMP_ULE, arg(0), arg(1));
      break;
    case Z3_OP_UGT:
      Res = F.icmp(CmpInst::ICMP_UGT, arg(0), arg(1));
      break;
    case Z3_OP_UGEQ:
      Res = F.icmp(CmpInst::ICMP_UGE, arg(0), arg(1));
      break;
    case Z3_OP_SLT:
      Res = F.icmp(CmpInst::ICMP_SLT, arg(0), arg(1));
      break;
    case Z3_OP_SLEQ:
      Res = F.icmp(CmpInst::ICMP_SLE, arg(0), arg(1));
      break;
    case Z3_OP_SGT:
      Res = F.icmp(CmpInst::ICMP_SGT, arg(0), arg(1));
      break;
    case Z3_OP_SGEQ:
      Res = F.icmp(CmpInst::ICMP_SGE, arg(0), arg(1));
      break;
    case Z3_OP_ITE: {
      if (NumArgs != 3)
        throw std::runtime_error("ite arity");
      Res = F.select(arg(0), arg(1), arg(2));
      break;
    }
    case Z3_OP_UNINTERPRETED: {
      auto UI = UFInfoBySym.find(Sym);
      if (UI == UFInfoBySym.end())
        throw std::runtime_error("unknown uf");
      const Z3UFInfo &Info = UI->second;
      if (Info.K == Z3UFInfo::Kind::Drf) {
        if (NumArgs != 1)
          throw std::runtime_error("drf arity");
        Res = F.deref(arg(0), Info.RetTy);
      } else if (Info.K == Z3UFInfo::Kind::Cast) {
        if (NumArgs != 1)
          throw std::runtime_error("cast arity");
        Res = F.cast(Info.CastOp, Info.CastDstTy, arg(0));
      } else if (Info.K == Z3UFInfo::Kind::Gep) {
        if (NumArgs != (1 + Info.GepNumIdx))
          throw std::runtime_error("gep arity");
        ExprRef Base = arg(0);
        SmallVector<ExprRef, 8> Idxs;
        Idxs.reserve(NumArgs - 1);
        for (unsigned i = 1; i < NumArgs; ++i)
          Idxs.push_back(arg(i));
        Res = F.gep(Info.GepSourceEltTy, Info.GepInBounds, Base, Idxs,
                    Info.GepResultTy);
      } else {
        throw std::runtime_error("unsupported uf kind");
      }
      break;
    }
    default:
      throw std::runtime_error("unsupported z3 op");
    }

    Memo.try_emplace(Raw, Res);
    return Res;
  }

  void clearPerQueryState() {
    BoundConsts.clear();
    BoundMemo.clear();
    BoundPool.clear();
    ShadowDepth = 0;
  }

  ExprRef run(const ExprRef &TrimCond) {
    if (!TrimCond)
      return nullptr;
    if (TrimCond->Kind == ExprKind::BoolConst)
      return TrimCond;

    auto CacheIt = QECache.find(TrimCond);
    if (CacheIt != QECache.end())
      return CacheIt->second;

    ExprRef Result = nullptr;
    try {
      clearPerQueryState();
      z3::expr In = toZ3(TrimCond);
      clearPerQueryState();

      z3::goal G(Ctx);
      G.add(In);

      z3::apply_result R = QETactic(G);

      z3::expr Out = Ctx.bool_val(true);
      if (R.size() == 1) {
        Out = R[0].as_expr();
      } else if (R.size() > 1) {
        z3::expr_vector Goals(Ctx);
        for (unsigned i = 0; i < R.size(); ++i)
          Goals.push_back(R[i].as_expr());
        Out = z3::mk_and(Goals);
      }

      Out = Out.simplify();
      if (Out.is_true()) {
        Result = F.boolConst(true);
      } else if (Out.is_false()) {
        Result = F.boolConst(false);
      } else if (IntSem != Z3IntSemanticsKind::Math) {
        DenseMap<Z3_ast, ExprRef> FromMemo;
        Result = fromZ3Impl(Out, FromMemo);
      }
    } catch (...) {
      clearPerQueryState();
      Result = nullptr;
    }

    QECache.try_emplace(TrimCond, Result);
    return Result;
  }
};

} // namespace

struct Z3QERunner::Impl {
  Z3QESession Session;
  Impl(const ExprFactory &F, Module &M)
      : Session(F, M, getZ3IntSemantics()) {}
};

Z3QERunner::Z3QERunner(const ExprFactory &F, Module &M)
    : PImpl(std::make_unique<Impl>(F, M)) {}

Z3QERunner::~Z3QERunner() = default;

ExprRef Z3QERunner::run(const ExprRef &TrimCond) {
  return PImpl->Session.run(TrimCond);
}

ExprRef tryEliminateExistsByZ3QE(const ExprFactory &F, Module &M,
                                 const ExprRef &TrimCond) {
  if (!TrimCond)
    return nullptr;
  if (TrimCond->Kind == ExprKind::BoolConst)
    return TrimCond;
  Z3QERunner Runner(F, M);
  return Runner.run(TrimCond);
}
