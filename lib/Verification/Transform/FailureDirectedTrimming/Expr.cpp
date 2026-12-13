#include "Verification/Transform/FailureDirectedTrimming/FailureDirectedTrimmingImpl.h"

#include <llvm/ADT/Hashing.h>
#include <llvm/IR/DerivedTypes.h>

using namespace llvm;

// Expression language for safety/trimming conditions.
//
// All Expr nodes are arena-owned and hash-consed inside ExprFactory, giving:
//   - O(1) structural equality (pointer identity)
//   - O(1) deterministic node IDs (for canonical And/Or ordering)
//   - O(1) bitflag queries (HasDeref, HasBoundVar, HasForall, HasExists, HasVar)
//   - Memoized O(|DAG|) substitution, negation, deref/var collection, and
//     stringification.

namespace {

static unsigned computeExprHash(const Expr &E) {
  hash_code H = hash_combine(static_cast<uint8_t>(E.Kind), E.Ty);
  switch (E.Kind) {
  case ExprKind::BoolConst:
    H = hash_combine(H, E.BoolVal);
    break;
  case ExprKind::IntConst:
    H = hash_combine(H, E.IntVal);
    break;
  case ExprKind::Var:
    H = hash_combine(H, E.VarVal);
    break;
  case ExprKind::BoundVar:
    H = hash_combine(H, E.BoundId);
    break;
  case ExprKind::ICmp:
    H = hash_combine(H, static_cast<unsigned>(E.Pred));
    break;
  case ExprKind::Deref:
    H = hash_combine(H, E.DerefValueTy);
    break;
  case ExprKind::Cast:
    H = hash_combine(H, static_cast<unsigned>(E.CastOp));
    break;
  case ExprKind::Gep:
    H = hash_combine(H, E.GepSourceEltTy, E.GepInBounds);
    break;
  case ExprKind::Forall:
  case ExprKind::Exists:
    H = hash_combine(H, E.BoundId, E.DerefValueTy);
    break;
  default:
    break;
  }
  for (ExprRef Arg : E.Args)
    H = hash_combine(H, Arg);
  return static_cast<unsigned>(H);
}

static uint8_t computeExprFlags(const Expr &E) {
  uint8_t Flags = EF_None;
  switch (E.Kind) {
  case ExprKind::Var:
    Flags |= EF_HasVar;
    break;
  case ExprKind::BoundVar:
    Flags |= EF_HasBoundVar;
    break;
  case ExprKind::Deref:
    Flags |= EF_HasDeref;
    break;
  case ExprKind::Forall:
    Flags |= EF_HasForall;
    break;
  case ExprKind::Exists:
    Flags |= EF_HasExists;
    break;
  default:
    break;
  }
  for (ExprRef Arg : E.Args) {
    if (Arg)
      Flags |= Arg->Flags;
  }
  return Flags;
}

static ExprRef rebuildWithKids(const ExprFactory &F, const Expr *E,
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

// -----------------------------------------------------------------------------
// ExprNodeInfo
// -----------------------------------------------------------------------------
bool ExprNodeInfo::isEqual(const Expr *A, const Expr *B) {
  if (A == B)
    return true;
  if (A == getEmptyKey() || B == getEmptyKey() || A == getTombstoneKey() ||
      B == getTombstoneKey())
    return false;
  if (A->Hash != B->Hash || A->Kind != B->Kind || A->Ty != B->Ty ||
      A->Args.size() != B->Args.size())
    return false;
  switch (A->Kind) {
  case ExprKind::BoolConst:
    return A->BoolVal == B->BoolVal;
  case ExprKind::IntConst:
    return A->IntVal.getBitWidth() == B->IntVal.getBitWidth() &&
           A->IntVal == B->IntVal;
  case ExprKind::Var:
    return A->VarVal == B->VarVal;
  case ExprKind::BoundVar:
    return A->BoundId == B->BoundId;
  case ExprKind::ICmp:
    if (A->Pred != B->Pred)
      return false;
    break;
  case ExprKind::Deref:
    if (A->DerefValueTy != B->DerefValueTy)
      return false;
    break;
  case ExprKind::Cast:
    if (A->CastOp != B->CastOp)
      return false;
    break;
  case ExprKind::Gep:
    if (A->GepSourceEltTy != B->GepSourceEltTy ||
        A->GepInBounds != B->GepInBounds)
      return false;
    break;
  case ExprKind::Forall:
  case ExprKind::Exists:
    if (A->BoundId != B->BoundId || A->DerefValueTy != B->DerefValueTy)
      return false;
    break;
  default:
    break;
  }
  for (size_t i = 0, e = A->Args.size(); i < e; ++i) {
    if (A->Args[i] != B->Args[i])
      return false;
  }
  return true;
}

// -----------------------------------------------------------------------------
// BoundKeyInfo
// -----------------------------------------------------------------------------
BoundKey BoundKeyInfo::getTombstoneKey() {
  return {reinterpret_cast<const Instruction *>(~uintptr_t(0)), ~uint64_t(0),
          reinterpret_cast<Type *>(~uintptr_t(0))};
}

unsigned BoundKeyInfo::getHashValue(const BoundKey &K) {
  return static_cast<unsigned>(
      llvm::hash_combine(reinterpret_cast<uintptr_t>(K.Inst), K.Tag,
                         reinterpret_cast<uintptr_t>(K.Ty)));
}

bool BoundKeyInfo::isEqual(const BoundKey &LHS, const BoundKey &RHS) {
  return LHS.Inst == RHS.Inst && LHS.Tag == RHS.Tag && LHS.Ty == RHS.Ty;
}

uint32_t BoundVarManager::getId(const Instruction *I, uint64_t Tag, Type *Ty) {
  BoundKey K{I, Tag, Ty};
  auto Res = Ids.try_emplace(K, NextId);
  if (Res.second)
    ++NextId;
  return Res.first->second;
}

// -----------------------------------------------------------------------------
// ExprFactory
// -----------------------------------------------------------------------------
ExprFactory::ExprFactory(LLVMContext &C)
    : Ctx(C), Int1Ty(Type::getInt1Ty(C)) {
  Expr T;
  T.Kind = ExprKind::BoolConst;
  T.Ty = Int1Ty;
  T.BoolVal = true;
  TrueExpr = intern(std::move(T));

  Expr F;
  F.Kind = ExprKind::BoolConst;
  F.Ty = Int1Ty;
  F.BoolVal = false;
  FalseExpr = intern(std::move(F));
}

ExprRef ExprFactory::intern(Expr &&Candidate) const {
  Candidate.Hash = computeExprHash(Candidate);
  auto It = InternTable.find(&Candidate);
  if (It != InternTable.end())
    return *It;
  Candidate.Flags = computeExprFlags(Candidate);
  Candidate.Id = static_cast<uint32_t>(Arena.size() + 1);
  Arena.push_back(std::move(Candidate));
  const Expr *Stored = &Arena.back();
  InternTable.insert(Stored);
  return Stored;
}

ExprRef ExprFactory::intConst(const APInt &V, IntegerType *Ty) const {
  Expr E;
  E.Kind = ExprKind::IntConst;
  E.Ty = Ty;
  E.IntVal = V;
  return intern(std::move(E));
}

ExprRef ExprFactory::var(const Value *V) const {
  auto It = VarCache.find(V);
  if (It != VarCache.end())
    return It->second;
  Expr E;
  E.Kind = ExprKind::Var;
  E.Ty = V->getType();
  E.VarVal = V;
  ExprRef Ref = intern(std::move(E));
  VarCache.try_emplace(V, Ref);
  return Ref;
}

ExprRef ExprFactory::boundVar(uint32_t Id, Type *Ty) const {
  const std::pair<uint32_t, Type *> Key{Id, Ty};
  auto It = BoundVarCache.find(Key);
  if (It != BoundVarCache.end())
    return It->second;
  Expr E;
  E.Kind = ExprKind::BoundVar;
  E.Ty = Ty;
  E.BoundId = Id;
  ExprRef Ref = intern(std::move(E));
  BoundVarCache.try_emplace(Key, Ref);
  return Ref;
}

ExprRef ExprFactory::not_(ExprRef A) const {
  if (!A)
    return nullptr;
  if (A->Kind == ExprKind::BoolConst)
    return boolConst(!A->BoolVal);
  if (A->Kind == ExprKind::Not)
    return A->Args.empty() ? nullptr : A->Args[0];
  Expr E;
  E.Kind = ExprKind::Not;
  E.Ty = Int1Ty;
  E.Args.push_back(A);
  return intern(std::move(E));
}

ExprRef ExprFactory::and_(ArrayRef<ExprRef> Children) const {
  SmallVector<ExprRef, 8> Norm;
  Norm.reserve(Children.size());

  auto pushChild = [&](ExprRef C) -> bool {
    if (!C)
      return true;
    if (C->Kind == ExprKind::BoolConst) {
      if (!C->BoolVal)
        return false; // Absorbing false
      return true;    // Neutral true
    }
    Norm.push_back(C);
    return true;
  };

  for (ExprRef C : Children) {
    if (!C)
      continue;
    if (C->Kind == ExprKind::And) {
      for (ExprRef Sub : C->Args) {
        if (!pushChild(Sub))
          return FalseExpr;
      }
    } else {
      if (!pushChild(C))
        return FalseExpr;
    }
  }

  if (Norm.empty())
    return TrueExpr;
  if (Norm.size() == 1)
    return Norm[0];

  // Canonical deterministic ordering by sequential node ID and deduplication.
  std::sort(Norm.begin(), Norm.end(),
            [](ExprRef A, ExprRef B) { return A->Id < B->Id; });
  Norm.erase(std::unique(Norm.begin(), Norm.end()), Norm.end());
  if (Norm.size() == 1)
    return Norm[0];

  Expr E;
  E.Kind = ExprKind::And;
  E.Ty = Int1Ty;
  E.Args.assign(Norm.begin(), Norm.end());
  return intern(std::move(E));
}

ExprRef ExprFactory::or_(ArrayRef<ExprRef> Children) const {
  SmallVector<ExprRef, 8> Norm;
  Norm.reserve(Children.size());

  auto pushChild = [&](ExprRef C) -> bool {
    if (!C)
      return true;
    if (C->Kind == ExprKind::BoolConst) {
      if (C->BoolVal)
        return false; // Absorbing true
      return true;    // Neutral false
    }
    Norm.push_back(C);
    return true;
  };

  for (ExprRef C : Children) {
    if (!C)
      continue;
    if (C->Kind == ExprKind::Or) {
      for (ExprRef Sub : C->Args) {
        if (!pushChild(Sub))
          return TrueExpr;
      }
    } else {
      if (!pushChild(C))
        return TrueExpr;
    }
  }

  if (Norm.empty())
    return FalseExpr;
  if (Norm.size() == 1)
    return Norm[0];

  std::sort(Norm.begin(), Norm.end(),
            [](ExprRef A, ExprRef B) { return A->Id < B->Id; });
  Norm.erase(std::unique(Norm.begin(), Norm.end()), Norm.end());
  if (Norm.size() == 1)
    return Norm[0];

  Expr E;
  E.Kind = ExprKind::Or;
  E.Ty = Int1Ty;
  E.Args.assign(Norm.begin(), Norm.end());
  return intern(std::move(E));
}

static ExprRef mkBin(const ExprFactory &F, ExprKind K, ExprRef A, ExprRef B) {
  if (!A || !B)
    return nullptr;
  Expr E;
  E.Kind = K;
  E.Ty = A->Ty;
  E.Args.push_back(A);
  E.Args.push_back(B);
  return F.intern(std::move(E));
}

ExprRef ExprFactory::add(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::Add, A, B);
}

ExprRef ExprFactory::sub(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::Sub, A, B);
}

ExprRef ExprFactory::mul(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::Mul, A, B);
}

ExprRef ExprFactory::band(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::BAnd, A, B);
}

ExprRef ExprFactory::bor(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::BOr, A, B);
}

ExprRef ExprFactory::bxor(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::BXor, A, B);
}

ExprRef ExprFactory::shl(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::Shl, A, B);
}

ExprRef ExprFactory::lshr(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::LShr, A, B);
}

ExprRef ExprFactory::ashr(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::AShr, A, B);
}

ExprRef ExprFactory::udiv(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::UDiv, A, B);
}

ExprRef ExprFactory::sdiv(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::SDiv, A, B);
}

ExprRef ExprFactory::urem(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::URem, A, B);
}

ExprRef ExprFactory::srem(ExprRef A, ExprRef B) const {
  return mkBin(*this, ExprKind::SRem, A, B);
}

ExprRef ExprFactory::icmp(CmpInst::Predicate P, ExprRef A, ExprRef B) const {
  if (!A || !B)
    return nullptr;
  Expr E;
  E.Kind = ExprKind::ICmp;
  E.Ty = Int1Ty;
  E.Pred = P;
  E.Args.push_back(A);
  E.Args.push_back(B);
  return intern(std::move(E));
}

ExprRef ExprFactory::implies(ExprRef Cond, ExprRef Then) const {
  if (Then == TrueExpr)
    return TrueExpr;
  if (Cond == FalseExpr)
    return TrueExpr;
  if (Cond == TrueExpr)
    return Then;
  if (Then == FalseExpr)
    return not_(Cond);
  ExprRef Pair[2] = {not_(Cond), Then};
  return or_(Pair);
}

ExprRef ExprFactory::select(ExprRef Cond, ExprRef T, ExprRef F) const {
  if (!Cond || !T || !F)
    return nullptr;
  if (Cond->Kind == ExprKind::BoolConst)
    return Cond->BoolVal ? T : F;
  if (T == F)
    return T;
  Expr E;
  E.Kind = ExprKind::Select;
  E.Ty = T->Ty;
  E.Args.push_back(Cond);
  E.Args.push_back(T);
  E.Args.push_back(F);
  return intern(std::move(E));
}

ExprRef ExprFactory::deref(ExprRef Ptr, Type *ValueTy) const {
  if (!Ptr || !ValueTy)
    return nullptr;
  Expr E;
  E.Kind = ExprKind::Deref;
  E.Ty = ValueTy;
  E.DerefValueTy = ValueTy;
  E.Args.push_back(Ptr);
  return intern(std::move(E));
}

ExprRef ExprFactory::cast(Instruction::CastOps Op, Type *DstTy,
                          ExprRef Src) const {
  if (!Src || !DstTy)
    return nullptr;
  Expr E;
  E.Kind = ExprKind::Cast;
  E.Ty = DstTy;
  E.CastOp = Op;
  E.Args.push_back(Src);
  return intern(std::move(E));
}

ExprRef ExprFactory::gep(Type *SourceEltTy, bool InBounds, ExprRef BasePtr,
                         ArrayRef<ExprRef> Indices, Type *ResultTy) const {
  if (!BasePtr || !ResultTy || !SourceEltTy)
    return nullptr;
  Expr E;
  E.Kind = ExprKind::Gep;
  E.Ty = ResultTy;
  E.GepSourceEltTy = SourceEltTy;
  E.GepInBounds = InBounds;
  E.Args.reserve(1 + Indices.size());
  E.Args.push_back(BasePtr);
  E.Args.append(Indices.begin(), Indices.end());
  return intern(std::move(E));
}

ExprRef ExprFactory::forall(uint32_t Id, Type *Ty, ExprRef Body) const {
  if (!Body || Body->Kind == ExprKind::BoolConst || !Body->hasBoundVar())
    return Body;
  Expr E;
  E.Kind = ExprKind::Forall;
  E.Ty = Int1Ty;
  E.BoundId = Id;
  E.DerefValueTy = Ty;
  E.Args.push_back(Body);
  return intern(std::move(E));
}

ExprRef ExprFactory::exists(uint32_t Id, Type *Ty, ExprRef Body) const {
  if (!Body || Body->Kind == ExprKind::BoolConst || !Body->hasBoundVar())
    return Body;
  Expr E;
  E.Kind = ExprKind::Exists;
  E.Ty = Int1Ty;
  E.BoundId = Id;
  E.DerefValueTy = Ty;
  E.Args.push_back(Body);
  return intern(std::move(E));
}

// -----------------------------------------------------------------------------
// exprToString (memoized), exprEquals (O(1)), exprContainsKind (O(1) for flags)
// -----------------------------------------------------------------------------
static const std::string &
exprToStringMemo(const ExprRef &E, DenseMap<const Expr *, std::string> &Memo) {
  static const std::string NullStr = "<null>";
  if (!E)
    return NullStr;

  auto It = Memo.find(E);
  if (It != Memo.end())
    return It->second;

  std::string Out;
  switch (E->Kind) {
  case ExprKind::BoolConst:
    Out = E->BoolVal ? "true" : "false";
    break;
  case ExprKind::IntConst: {
    raw_string_ostream OS(Out);
    OS << E->IntVal;
    OS.flush();
    break;
  }
  case ExprKind::Var:
    if (E->VarVal && E->VarVal->hasName())
      Out = ("%" + E->VarVal->getName()).str();
    else
      Out = "<var#" + std::to_string(E->Id) + ">";
    break;
  case ExprKind::BoundVar:
    Out = "$b" + std::to_string(E->BoundId);
    break;
  case ExprKind::Not:
    Out = "(!" + exprToStringMemo(E->Args[0], Memo) + ")";
    break;
  case ExprKind::And:
  case ExprKind::Or: {
    SmallVector<StringRef, 8> Parts;
    Parts.reserve(E->Args.size());
    for (ExprRef C : E->Args)
      Parts.push_back(exprToStringMemo(C, Memo));
    std::sort(Parts.begin(), Parts.end());
    const char *Sep = (E->Kind == ExprKind::And) ? " && " : " || ";
    Out.push_back('(');
    for (size_t i = 0; i < Parts.size(); ++i) {
      if (i)
        Out.append(Sep);
      Out.append(Parts[i].data(), Parts[i].size());
    }
    Out.push_back(')');
    break;
  }
  case ExprKind::Add:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " + " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::Sub:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " - " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::Mul:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " * " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::BAnd:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " & " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::BOr:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " | " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::BXor:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " ^ " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::Shl:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " << " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::LShr:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " l>> " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::AShr:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " a>> " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::UDiv:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " u/ " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::SDiv:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " s/ " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::URem:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " u% " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::SRem:
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " s% " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  case ExprKind::ICmp: {
    StringRef Op = CmpInst::getPredicateName(E->Pred);
    Out = "(" + exprToStringMemo(E->Args[0], Memo) + " " + Op.str() + " " +
          exprToStringMemo(E->Args[1], Memo) + ")";
    break;
  }
  case ExprKind::Select:
    Out = "(select " + exprToStringMemo(E->Args[0], Memo) + " ? " +
          exprToStringMemo(E->Args[1], Memo) + " : " +
          exprToStringMemo(E->Args[2], Memo) + ")";
    break;
  case ExprKind::Deref:
    Out = "(*" + exprToStringMemo(E->Args[0], Memo) + ")";
    break;
  case ExprKind::Cast:
    Out = "(cast " + std::to_string(static_cast<unsigned>(E->CastOp)) + " " +
          exprToStringMemo(E->Args[0], Memo) + ")";
    break;
  case ExprKind::Gep:
    Out = "(gep " + exprToStringMemo(E->Args[0], Memo);
    for (size_t i = 1; i < E->Args.size(); ++i) {
      Out += ", ";
      Out += exprToStringMemo(E->Args[i], Memo);
    }
    Out.push_back(')');
    break;
  case ExprKind::Forall:
    Out = "(forall $" + std::to_string(E->BoundId) + ". " +
          exprToStringMemo(E->Args[0], Memo) + ")";
    break;
  case ExprKind::Exists:
    Out = "(exists $" + std::to_string(E->BoundId) + ". " +
          exprToStringMemo(E->Args[0], Memo) + ")";
    break;
  }

  return Memo.try_emplace(E, std::move(Out)).first->second;
}

std::string exprToString(const ExprRef &E) {
  DenseMap<const Expr *, std::string> Memo;
  return exprToStringMemo(E, Memo);
}

bool exprEquals(const ExprRef &A, const ExprRef &B) { return A == B; }

bool exprContainsKind(const ExprRef &E, ExprKind K) {
  if (!E)
    return false;
  switch (K) {
  case ExprKind::Deref:
    return E->hasDeref();
  case ExprKind::BoundVar:
    return E->hasBoundVar();
  case ExprKind::Forall:
    return E->hasForall();
  case ExprKind::Exists:
    return E->hasExists();
  case ExprKind::Var:
    return E->hasVar();
  default:
    break;
  }

  DenseSet<const Expr *> Visited;
  SmallVector<const Expr *, 16> Stack;
  Stack.push_back(E);
  Visited.insert(E);
  while (!Stack.empty()) {
    const Expr *Cur = Stack.pop_back_val();
    if (Cur->Kind == K)
      return true;
    for (ExprRef C : Cur->Args) {
      if (C && Visited.insert(C).second)
        Stack.push_back(C);
    }
  }
  return false;
}

bool exprContainsBoundVar(const ExprRef &E, uint32_t Id) {
  if (!E || !E->hasBoundVar())
    return false;

  DenseSet<const Expr *> Visited;
  SmallVector<const Expr *, 16> Stack;
  Stack.push_back(E);
  Visited.insert(E);
  while (!Stack.empty()) {
    const Expr *Cur = Stack.pop_back_val();
    if (Cur->Kind == ExprKind::BoundVar) {
      if (Cur->BoundId == Id)
        return true;
      continue;
    }
    if ((Cur->Kind == ExprKind::Forall || Cur->Kind == ExprKind::Exists) &&
        Cur->BoundId == Id)
      continue; // Shadowed
    for (ExprRef C : Cur->Args) {
      if (C && C->hasBoundVar() && Visited.insert(C).second)
        Stack.push_back(C);
    }
  }
  return false;
}

bool isNullPtrExpr(const ExprRef &E) {
  if (!E || E->Kind != ExprKind::Var || !E->Ty || !E->Ty->isPointerTy())
    return false;
  const auto *C = dyn_cast_or_null<Constant>(E->VarVal);
  return C && C->isNullValue();
}

bool mayAliasPtrExpr(const ExprRef &AIn, const ExprRef &BIn,
                     const LazyAliasAnalysis &AA) {
  ExprRef A = AIn;
  ExprRef B = BIn;
  if (!A || !B)
    return true;
  if (!A->Ty || !B->Ty || !A->Ty->isPointerTy() || !B->Ty->isPointerTy())
    return true;

  // Strip BitCast layers iteratively before performing alias queries.
  while (A->Kind == ExprKind::Cast && A->CastOp == Instruction::BitCast &&
         !A->Args.empty() && A->Args[0] && A->Args[0]->Ty &&
         A->Args[0]->Ty->isPointerTy()) {
    A = A->Args[0];
  }
  while (B->Kind == ExprKind::Cast && B->CastOp == Instruction::BitCast &&
         !B->Args.empty() && B->Args[0] && B->Args[0]->Ty &&
         B->Args[0]->Ty->isPointerTy()) {
    B = B->Args[0];
  }

  const bool ANull = isNullPtrExpr(A);
  const bool BNull = isNullPtrExpr(B);
  if (ANull || BNull)
    return ANull && BNull;

  if (A == B)
    return true;

  if (A->Kind == ExprKind::Var && B->Kind == ExprKind::Var)
    return AA.mayAlias(A->VarVal, B->VarVal);

  if (A->hasDeref() || B->hasDeref() || A->hasBoundVar() || B->hasBoundVar())
    return true;

  return true;
}

// -----------------------------------------------------------------------------
// substitute (properly memoized DAG traversal with structural sharing)
// -----------------------------------------------------------------------------
static ExprRef substituteImpl(const ExprFactory &F, ExprRef E, const Subst &S,
                              DenseMap<const Expr *, ExprRef> &Memo,
                              bool HasVarSubst, bool HasBoundSubst) {
  if (!E)
    return nullptr;

  if ((!HasVarSubst || !E->hasVar()) && (!HasBoundSubst || !E->hasBoundVar()))
    return E;

  auto It = Memo.find(E);
  if (It != Memo.end())
    return It->second;

  ExprRef Out = E;
  switch (E->Kind) {
  case ExprKind::Var: {
    if (HasVarSubst) {
      auto I = S.Vars.find(E->VarVal);
      if (I != S.Vars.end())
        Out = I->second;
    }
    break;
  }
  case ExprKind::BoundVar: {
    if (HasBoundSubst) {
      auto I = S.Bound.find(E->BoundId);
      if (I != S.Bound.end())
        Out = I->second;
    }
    break;
  }
  case ExprKind::BoolConst:
  case ExprKind::IntConst:
    break;
  case ExprKind::Forall:
  case ExprKind::Exists: {
    ExprRef Body;
    if (HasBoundSubst && S.Bound.count(E->BoundId)) {
      Subst ShadowS = S;
      ShadowS.Bound.erase(E->BoundId);
      DenseMap<const Expr *, ExprRef> ShadowMemo;
      Body = substituteImpl(F, E->Args[0], ShadowS, ShadowMemo, HasVarSubst,
                            !ShadowS.Bound.empty());
    } else {
      Body =
          substituteImpl(F, E->Args[0], S, Memo, HasVarSubst, HasBoundSubst);
    }
    if (Body != E->Args[0]) {
      Out = (E->Kind == ExprKind::Forall)
                ? F.forall(E->BoundId, E->DerefValueTy, Body)
                : F.exists(E->BoundId, E->DerefValueTy, Body);
    }
    break;
  }
  default: {
    SmallVector<ExprRef, 4> Kids;
    Kids.reserve(E->Args.size());
    bool AnyChanged = false;
    for (ExprRef C : E->Args) {
      ExprRef NC = substituteImpl(F, C, S, Memo, HasVarSubst, HasBoundSubst);
      if (NC != C)
        AnyChanged = true;
      Kids.push_back(NC);
    }
    if (AnyChanged)
      Out = rebuildWithKids(F, E, Kids);
    break;
  }
  }

  Memo.try_emplace(E, Out);
  return Out;
}

ExprRef substitute(const ExprFactory &F, const ExprRef &E, const Subst &S) {
  if (!E)
    return nullptr;
  const bool HasVarSubst = !S.Vars.empty();
  const bool HasBoundSubst = !S.Bound.empty();
  if (!HasVarSubst && !HasBoundSubst)
    return E;
  if ((!HasVarSubst || !E->hasVar()) && (!HasBoundSubst || !E->hasBoundVar()))
    return E;
  DenseMap<const Expr *, ExprRef> Memo;
  return substituteImpl(F, E, S, Memo, HasVarSubst, HasBoundSubst);
}

static ExprRef substituteSingleVarImpl(const ExprFactory &F, ExprRef E,
                                       const Value *Var, ExprRef Repl,
                                       DenseMap<const Expr *, ExprRef> &Memo) {
  if (!E || !E->hasVar())
    return E;
  if (E->Kind == ExprKind::Var)
    return (E->VarVal == Var) ? Repl : E;

  auto It = Memo.find(E);
  if (It != Memo.end())
    return It->second;

  SmallVector<ExprRef, 4> Kids;
  Kids.reserve(E->Args.size());
  bool AnyChanged = false;
  for (ExprRef C : E->Args) {
    ExprRef NC = substituteSingleVarImpl(F, C, Var, Repl, Memo);
    if (NC != C)
      AnyChanged = true;
    Kids.push_back(NC);
  }
  ExprRef Out = AnyChanged ? rebuildWithKids(F, E, Kids) : E;
  Memo.try_emplace(E, Out);
  return Out;
}

ExprRef substituteSingleVar(const ExprFactory &F, const ExprRef &E,
                            const Value *Var, ExprRef Repl) {
  if (!E || !E->hasVar() || !Var)
    return E;
  DenseMap<const Expr *, ExprRef> Memo;
  return substituteSingleVarImpl(F, E, Var, Repl, Memo);
}

void collectDerefPtrs(const ExprRef &E, std::vector<ExprRef> &Out) {
  if (!E || !E->hasDeref())
    return;
  DenseSet<const Expr *> Visited;
  DenseSet<const Expr *> SeenPtrs;
  SmallVector<const Expr *, 16> Stack;
  Stack.push_back(E);
  Visited.insert(E);
  while (!Stack.empty()) {
    const Expr *Cur = Stack.pop_back_val();
    if (Cur->Kind == ExprKind::Deref && !Cur->Args.empty() && Cur->Args[0]) {
      if (SeenPtrs.insert(Cur->Args[0]).second)
        Out.push_back(Cur->Args[0]);
    }
    for (ExprRef C : Cur->Args) {
      if (C && C->hasDeref() && Visited.insert(C).second)
        Stack.push_back(C);
    }
  }
}

void collectDerefNodes(const ExprRef &E, std::vector<ExprRef> &Out) {
  if (!E || !E->hasDeref())
    return;
  DenseSet<const Expr *> Visited;
  SmallVector<const Expr *, 16> Stack;
  Stack.push_back(E);
  Visited.insert(E);
  while (!Stack.empty()) {
    const Expr *Cur = Stack.pop_back_val();
    if (Cur->Kind == ExprKind::Deref)
      Out.push_back(Cur);
    for (ExprRef C : Cur->Args) {
      if (C && C->hasDeref() && Visited.insert(C).second)
        Stack.push_back(C);
    }
  }
}

void collectPointerVars(const ExprRef &E, SmallVectorImpl<const Value *> &Out) {
  if (!E || !E->hasVar())
    return;
  DenseSet<const Expr *> Visited;
  SmallPtrSet<const Value *, 8> SeenVars;
  SmallVector<const Expr *, 16> Stack;
  Stack.push_back(E);
  Visited.insert(E);
  while (!Stack.empty()) {
    const Expr *Cur = Stack.pop_back_val();
    if (Cur->Kind == ExprKind::Var && Cur->VarVal && Cur->Ty &&
        Cur->Ty->isPointerTy()) {
      if (SeenVars.insert(Cur->VarVal).second)
        Out.push_back(Cur->VarVal);
    }
    for (ExprRef C : Cur->Args) {
      if (C && C->hasVar() && Visited.insert(C).second)
        Stack.push_back(C);
    }
  }
}

static ExprRef negateImpl(const ExprFactory &F, ExprRef E,
                          DenseMap<const Expr *, ExprRef> &Memo) {
  if (!E)
    return nullptr;
  auto It = Memo.find(E);
  if (It != Memo.end())
    return It->second;

  ExprRef Out = nullptr;
  switch (E->Kind) {
  case ExprKind::BoolConst:
    Out = F.boolConst(!E->BoolVal);
    break;
  case ExprKind::Not:
    Out = E->Args.empty() ? nullptr : E->Args[0];
    break;
  case ExprKind::And: {
    SmallVector<ExprRef, 8> Kids;
    Kids.reserve(E->Args.size());
    for (ExprRef C : E->Args)
      Kids.push_back(negateImpl(F, C, Memo));
    Out = F.or_(Kids);
    break;
  }
  case ExprKind::Or: {
    SmallVector<ExprRef, 8> Kids;
    Kids.reserve(E->Args.size());
    for (ExprRef C : E->Args)
      Kids.push_back(negateImpl(F, C, Memo));
    Out = F.and_(Kids);
    break;
  }
  case ExprKind::Forall:
    Out = F.exists(E->BoundId, E->DerefValueTy, negateImpl(F, E->Args[0], Memo));
    break;
  case ExprKind::Exists:
    Out = F.forall(E->BoundId, E->DerefValueTy, negateImpl(F, E->Args[0], Memo));
    break;
  default:
    Out = F.not_(E);
    break;
  }

  Memo.try_emplace(E, Out);
  return Out;
}

// Paper §5: trimming condition = ¬(safety condition). De Morgan for ∧/∨;
// quantifier flip: ¬∀x.φ → ∃x.¬φ, ¬∃x.φ → ∀x.¬φ.
ExprRef negateForTrimming(const ExprFactory &F, const ExprRef &E) {
  if (!E)
    return nullptr;
  DenseMap<const Expr *, ExprRef> Memo;
  return negateImpl(F, E, Memo);
}

// Paper §6 Bounding the instrumentation: cap conjuncts so simplified formula is
// weaker than original (subset of conjuncts ⇒ weaker trimming condition ⇒ prune
// fewer paths, still sound).
ExprRef boundConjuncts(const ExprFactory &F, const ExprRef &E, unsigned Max) {
  if (!E || Max == 0)
    return E;
  if (E->Kind != ExprKind::And)
    return E;
  if (E->Args.size() <= Max)
    return E;

  DenseMap<const Expr *, std::string> StrMemo;
  SmallVector<std::pair<StringRef, ExprRef>, 16> Pairs;
  Pairs.reserve(E->Args.size());
  for (ExprRef C : E->Args)
    Pairs.emplace_back(exprToStringMemo(C, StrMemo), C);

  auto Cmp = [](const std::pair<StringRef, ExprRef> &A,
                const std::pair<StringRef, ExprRef> &B) {
    if (A.first != B.first)
      return A.first < B.first;
    return A.second->Id < B.second->Id;
  };
  std::nth_element(Pairs.begin(), Pairs.begin() + Max, Pairs.end(), Cmp);

  SmallVector<ExprRef, 16> Keep;
  Keep.reserve(Max);
  for (unsigned i = 0; i < Max; ++i)
    Keep.push_back(Pairs[i].second);
  return F.and_(Keep);
}
