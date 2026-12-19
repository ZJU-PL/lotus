//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorReinterpretation.h ----===//
//
// Complete reinterpretation semantics for L(ELang) and LLVM IR from
// "Sound Bit-Precise Numerical Domains" (Sharma & Reps, VMCAI 2017):
//   - Section 3.1 / 4.2 / Figure 5 (Rules 1-22):
//       BVSFD_k[A[V; V']] relational abstract transformers,
//       BVSFD_k^{INT}[A[t; V]] abstract integers,
//       DependentVoc_t(i) backward dependency analysis,
//       LazyWrap^{type}(i) = WRAP_{t}^{type}(i ⊓ C(B_d)),
//       lazy vs. eager relational abstract composition (a1 ∘ a2).
//   - Shared lazy bit-precise state-level LLVM transfer (`postBitVectorSound`)
//     for `BVS<Base>` and `BVSFD<Base, K>`.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/FiniteDisjunctiveDomain.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

//===----------------------------------------------------------------------===//
// Concrete language L(ELang) (VMCAI'17 Section 2.4)
//===----------------------------------------------------------------------===//

namespace elang {

enum class CompareOp { Lt, Le, Eq, Ne, Ge, Gt };

inline CompareOp negateCompareOp(CompareOp op) {
  switch (op) {
  case CompareOp::Lt:
    return CompareOp::Ge;
  case CompareOp::Le:
    return CompareOp::Gt;
  case CompareOp::Eq:
    return CompareOp::Ne;
  case CompareOp::Ne:
    return CompareOp::Eq;
  case CompareOp::Ge:
    return CompareOp::Lt;
  case CompareOp::Gt:
    return CompareOp::Le;
  }
  return CompareOp::Eq;
}

struct Expr {
  enum class Kind { Const, Var, Add, Sub, Mul };
  Kind kind = Kind::Const;
  int64_t constant = 0;
  const llvm::Value *var = nullptr;
  std::shared_ptr<Expr> lhs;
  std::shared_ptr<Expr> rhs;

  static Expr makeConst(int64_t c) {
    Expr e;
    e.kind = Kind::Const;
    e.constant = c;
    return e;
  }
  static Expr makeVar(const llvm::Value *v) {
    Expr e;
    e.kind = Kind::Var;
    e.var = v;
    return e;
  }
  static Expr makeBinary(Kind k, Expr a, Expr b) {
    Expr e;
    e.kind = k;
    e.lhs = std::make_shared<Expr>(std::move(a));
    e.rhs = std::make_shared<Expr>(std::move(b));
    return e;
  }
  static Expr makeAdd(Expr a, Expr b) {
    return makeBinary(Kind::Add, std::move(a), std::move(b));
  }
  static Expr makeSub(Expr a, Expr b) {
    return makeBinary(Kind::Sub, std::move(a), std::move(b));
  }
  static Expr makeMul(Expr a, Expr b) {
    return makeBinary(Kind::Mul, std::move(a), std::move(b));
  }
};

struct Stmt {
  enum class Kind { Assign, Cast };
  Kind kind = Kind::Assign;
  const llvm::Value *dst = nullptr;
  Expr rhs;
  // Used for Cast: dst : dstType = src : srcType
  BitVectorWrapType dstType;
  const llvm::Value *src = nullptr;
  BitVectorWrapType srcType;

  static Stmt makeAssign(const llvm::Value *dstVar, Expr expr) {
    Stmt s;
    s.kind = Kind::Assign;
    s.dst = dstVar;
    s.rhs = std::move(expr);
    return s;
  }
  static Stmt makeCast(const llvm::Value *dstVar, BitVectorWrapType dstTy,
                       const llvm::Value *srcVar, BitVectorWrapType srcTy) {
    Stmt s;
    s.kind = Kind::Cast;
    s.dst = dstVar;
    s.dstType = dstTy;
    s.src = srcVar;
    s.srcType = srcTy;
    return s;
  }
};

struct Next {
  enum class Kind { Jump, CondBranch };
  Kind kind = Kind::Jump;
  std::string target;
  // Used for CondBranch: if lhs op_type rhs then jump target; elseNext
  const llvm::Value *lhs = nullptr;
  CompareOp op = CompareOp::Eq;
  BitVectorWrapType type;
  Expr rhs;
  std::shared_ptr<Next> elseNext;

  static Next makeJump(std::string label) {
    Next n;
    n.kind = Kind::Jump;
    n.target = std::move(label);
    return n;
  }
  static Next makeCondBranch(const llvm::Value *lhsVar, CompareOp cmpOp,
                             BitVectorWrapType ty, Expr rhsExpr,
                             std::string thenLabel, Next fallback) {
    Next n;
    n.kind = Kind::CondBranch;
    n.lhs = lhsVar;
    n.op = cmpOp;
    n.type = ty;
    n.rhs = std::move(rhsExpr);
    n.target = std::move(thenLabel);
    n.elseNext = std::make_shared<Next>(std::move(fallback));
    return n;
  }
};

struct Block {
  std::string label;
  std::vector<Stmt> stmts;
  Next next;
};

} // namespace elang

//===----------------------------------------------------------------------===//
// Relational Reinterpretation Engine (VMCAI'17 Figure 5, Rules 1-22)
//===----------------------------------------------------------------------===//

/// Relational abstract-transformer engine for `BVSFD_k[BaseDomain[V; V']]`
/// implementing all 22 reinterpretation rules of VMCAI'17 Figure 5, including:
/// - `BVSFD_k[A[V; V']]` abstract transformers over pre/post vocabularies,
/// - `BVSFD_k^{INT}[A[t; V]]` abstract integers,
/// - `DependentVoc_t(i)` backward dependency analysis & `LazyWrap^{type}(i)`,
/// - lazy and eager relational composition (`composeLazy`, `composeEager`).
template <typename BaseDomain, std::size_t K = 2>
class BitVectorReinterpreter {
public:
  using BaseState = typename BaseDomain::State;
  using DisjDomain = FiniteDisjunctiveDomain<BaseDomain>;
  using Transformer = FiniteDisjunctiveState<BaseState>;
  using AbstractInt = FiniteDisjunctiveState<BaseState>;

  explicit BitVectorReinterpreter(
      BaseDomain base = BaseDomain(),
      std::shared_ptr<bitvector_detail::SyntheticBitVectorVarPool> pool =
          std::make_shared<bitvector_detail::SyntheticBitVectorVarPool>())
      : fd_(std::move(base), K),
        pool_(pool ? std::move(pool)
                   : std::make_shared<
                         bitvector_detail::SyntheticBitVectorVarPool>()) {}

  const DisjDomain &disjunctiveDomain() const { return fd_; }
  DisjDomain &disjunctiveDomain() { return fd_; }
  const BaseDomain &baseDomain() const { return fd_.baseDomain(); }

  /// Register a program variable `v in V` with its finite bit-vector type,
  /// allocating its paired post-state variable `v' in V'`.
  const llvm::Value *registerVariable(const llvm::Value *preVar,
                                      BitVectorWrapType type) {
    if (!preVar || !preVar->getType()->isIntegerTy())
      return nullptr;
    auto it = preToPost_.find(preVar);
    if (it != preToPost_.end()) {
      varTypes_[preVar] = type;
      return it->second;
    }
    const llvm::Value *postVar =
        pool_->getOrCreateForOrigin("post", preVar, preVar->getType());
    preVars_.push_back(preVar);
    varTypes_[preVar] = type;
    preToPost_[preVar] = postVar;
    postToPre_[postVar] = preVar;
    return postVar;
  }

  const llvm::Value *postVar(const llvm::Value *preVar) const {
    auto it = preToPost_.find(preVar);
    return it == preToPost_.end() ? nullptr : it->second;
  }
  const std::vector<const llvm::Value *> &preVars() const { return preVars_; }
  BitVectorWrapType typeOf(const llvm::Value *preVar) const {
    auto it = varTypes_.find(preVar);
    if (it != varTypes_.end())
      return it->second;
    const unsigned w = preVar && preVar->getType()->isIntegerTy()
                           ? preVar->getType()->getIntegerBitWidth()
                           : 32;
    return BitVectorWrapType::signedType(w);
  }

  /// Identity abstract transformer `id`: `⋀_{v in V} (v' = v)`.
  Transformer identity() const {
    BaseState s = fd_.baseDomain().top();
    for (const llvm::Value *v : preVars_) {
      const llvm::Value *vp = preToPost_.at(v);
      bitvector_detail::assignAffineUnwrapped(fd_.baseDomain(), s, vp, v, 1, 0);
    }
    return Transformer{{std::move(s)}};
  }

  /// Conjoin bounding constraints `B_vars = ⋀_{v in vars} (m_v <= v <= M_v)`.
  Transformer boundPreState(Transformer a,
                            const std::set<const llvm::Value *> &vars) const {
    for (BaseState &d : a.disjuncts) {
      for (const llvm::Value *v : vars) {
        if (!v)
          continue;
        bitvector_detail::refineInterval(fd_.baseDomain(), d, v,
                                         bitvector_detail::wrapRange(typeOf(v)));
      }
    }
    return fd_.reduce(std::move(a));
  }

  /// Bound all registered pre-state variables (for function entry transformers
  /// such as `L0 -> L2` in VMCAI'17 Section 3.1).
  Transformer boundAllPreState(Transformer a) const {
    std::set<const llvm::Value *> all(preVars_.begin(), preVars_.end());
    return boundPreState(std::move(a), all);
  }

  //--- Rules 12-20: Operations on Abstract Integers BVSFD_k^{INT}[A[t; V]] ---

  /// Rule 12: `const_int(n) = C(t = n)`.
  AbstractInt constInt(int64_t n, const llvm::Value *t) const {
    BaseState s = fd_.baseDomain().top();
    bitvector_detail::refineInterval(fd_.baseDomain(), s, t, Interval::point(n));
    return AbstractInt{{std::move(s)}};
  }

  /// Rule 13: `get_const(i) = if π_{t}(i) is {t = n} then (true, n) else (false, 0)`.
  std::pair<bool, int64_t> getConst(const AbstractInt &i,
                                    const llvm::Value *t) const {
    if (fd_.isBottom(i))
      return {false, 0};
    Interval iv = DisjDomain::queryInterval(i, t);
    if (iv.isPoint() && iv.lo)
      return {true, *iv.lo};
    return {false, 0};
  }

  /// Rule 14: `mult(i1, i2)` (linear when either operand is a constant).
  AbstractInt mult(const AbstractInt &i1, const AbstractInt &i2,
                   const llvm::Value *t) const {
    if (fd_.isBottom(i1) || fd_.isBottom(i2))
      return fd_.bottom();
    auto [b1, n1] = getConst(i1, t);
    auto [b2, n2] = getConst(i2, t);
    if (!b1 && !b2)
      return fd_.top();
    const int64_t n = b1 ? n1 : n2;
    const AbstractInt &other = b1 ? i2 : i1;
    if (n == 0)
      return constInt(0, t);
    if (n == 1)
      return other;
    AbstractInt out;
    const llvm::Value *tPrime = pool_->createFresh("t_mul", t->getType());
    for (const BaseState &d : other.disjuncts) {
      BaseState branch = d;
      if (n == -1 &&
          bitvector_detail::CanAssignAffineUnwrapped<BaseDomain>::value) {
        bitvector_detail::assignAffineUnwrapped(fd_.baseDomain(), branch, t, t,
                                                -1, 0);
      } else if (fd_.baseDomain().supportsRename() &&
                 bitvector_detail::CanAddConstraints<BaseDomain>::value) {
        branch = fd_.baseDomain().renameVars(std::move(branch), {{t, tPrime}});
        LinearExpression eq;
        eq.terms[t] = 1;
        eq.terms[tPrime] = -Integer(n);
        bitvector_detail::addConstraints(
            fd_.baseDomain(), branch,
            {LinearConstraint{std::move(eq), LinearRelation::Equal}});
        branch = fd_.baseDomain().forgetVars(std::move(branch), {tPrime});
      } else {
        Interval scaled =
            bitvector_detail::queryInterval(fd_.baseDomain(), branch, t)
                .multiply(Interval::point(n));
        branch = bitvector_detail::forget(fd_.baseDomain(), std::move(branch), t);
        bitvector_detail::refineInterval(fd_.baseDomain(), branch, t, scaled);
      }
      if (!fd_.baseDomain().isBottom(branch))
        out.disjuncts.push_back(std::move(branch));
    }
    return fd_.reduce(std::move(out));
  }

  /// Rule 15: `add(i1, i2)` and `sub(i1, i2)`.
  AbstractInt addOrSub(const AbstractInt &i1, const AbstractInt &i2,
                       const llvm::Value *t, bool isSub) const {
    if (fd_.isBottom(i1) || fd_.isBottom(i2))
      return fd_.bottom();

    // Exact constant-offset fast path preserving all DBM/octagon relations.
    auto [b2, c2] = getConst(i2, t);
    if (b2) {
      const __int128 delta = isSub ? -static_cast<__int128>(c2) : c2;
      if (delta >= std::numeric_limits<int64_t>::min() &&
          delta <= std::numeric_limits<int64_t>::max()) {
        AbstractInt out;
        for (BaseState d : i1.disjuncts) {
          bitvector_detail::shiftVar(fd_.baseDomain(), d, t,
                                     static_cast<int64_t>(delta));
          if (!fd_.baseDomain().isBottom(d))
            out.disjuncts.push_back(std::move(d));
        }
        return fd_.reduce(std::move(out));
      }
    }
    auto [b1, c1] = getConst(i1, t);
    if (b1) {
      AbstractInt out;
      for (BaseState d : i2.disjuncts) {
        if (!isSub) {
          bitvector_detail::shiftVar(fd_.baseDomain(), d, t, c1);
        } else {
          bitvector_detail::assignAffineUnwrapped(fd_.baseDomain(), d, t, t, -1,
                                                  c1);
        }
        if (!fd_.baseDomain().isBottom(d))
          out.disjuncts.push_back(std::move(d));
      }
      return fd_.reduce(std::move(out));
    }

    // General two-operand rule:
    //   RM_{t',t''}(rho(i1, t, t') ⊓ rho(i2, t, t'') ⊓ C(t = t' ± t'')).
    const llvm::Value *t1 = pool_->createFresh("t_add1", t->getType());
    const llvm::Value *t2 = pool_->createFresh("t_add2", t->getType());
    AbstractInt out;
    for (const BaseState &d1 : i1.disjuncts) {
      for (const BaseState &d2 : i2.disjuncts) {
        BaseState r1 = fd_.baseDomain().renameVars(d1, {{t, t1}});
        BaseState r2 = fd_.baseDomain().renameVars(d2, {{t, t2}});
        BaseState m = fd_.baseDomain().meet(r1, r2);
        if (fd_.baseDomain().isBottom(m))
          continue;
        const Interval relIv =
            isSub
                ? bitvector_detail::queryRelationalDiffInterval(
                      fd_.baseDomain(), m, t1, t2)
                : bitvector_detail::queryRelationalSumInterval(
                      fd_.baseDomain(), m, t1, t2);
        if (relIv.isBottom())
          continue;
        if (!relIv.isTop())
          bitvector_detail::refineInterval(fd_.baseDomain(), m, t, relIv);
        LinearExpression eq;
        eq.terms[t] = 1;
        eq.terms[t1] = -1;
        eq.terms[t2] = isSub ? 1 : -1;
        bitvector_detail::addConstraints(
            fd_.baseDomain(), m,
            {LinearConstraint{std::move(eq), LinearRelation::Equal}});
        m = fd_.baseDomain().forgetVars(std::move(m), {t1, t2});
        if (!fd_.baseDomain().isBottom(m))
          out.disjuncts.push_back(std::move(m));
      }
    }
    return fd_.reduce(std::move(out));
  }

  AbstractInt add(const AbstractInt &i1, const AbstractInt &i2,
                  const llvm::Value *t) const {
    return addOrSub(i1, i2, t, false);
  }
  AbstractInt sub(const AbstractInt &i1, const AbstractInt &i2,
                  const llvm::Value *t) const {
    return addOrSub(i1, i2, t, true);
  }

  /// Rules 16-19: `i1 op i2` returning pre-state constraint over `V`.
  Transformer compare(const AbstractInt &i1, elang::CompareOp op,
                      const AbstractInt &i2, const llvm::Value *t) const {
    if (fd_.isBottom(i1) || fd_.isBottom(i2))
      return fd_.bottom();
    if (op == elang::CompareOp::Ne) {
      // Rule 19: (i1 != i2) = (i1 < i2) ⊔ (i1 > i2).
      return fd_.join(compare(i1, elang::CompareOp::Lt, i2, t),
                      compare(i1, elang::CompareOp::Gt, i2, t));
    }

    const llvm::Value *t1 = pool_->createFresh("t_cmp1", t->getType());
    const llvm::Value *t2 = pool_->createFresh("t_cmp2", t->getType());
    LinearConstraint constraint;
    switch (op) {
    case elang::CompareOp::Eq:
      constraint.relation = LinearRelation::Equal;
      constraint.expression.terms[t1] = 1;
      constraint.expression.terms[t2] = -1;
      break;
    case elang::CompareOp::Le:
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t1] = 1;
      constraint.expression.terms[t2] = -1;
      break;
    case elang::CompareOp::Ge:
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t2] = 1;
      constraint.expression.terms[t1] = -1;
      break;
    case elang::CompareOp::Gt: // Rule 17: t' >= t'' + 1 <=> t'' - t' + 1 <= 0
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t2] = 1;
      constraint.expression.terms[t1] = -1;
      constraint.expression.constant = 1;
      break;
    case elang::CompareOp::Lt: // Rule 18: t' <= t'' - 1 <=> t' - t'' + 1 <= 0
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t1] = 1;
      constraint.expression.terms[t2] = -1;
      constraint.expression.constant = 1;
      break;
    case elang::CompareOp::Ne:
      break;
    }

    Transformer out;
    for (const BaseState &d1 : i1.disjuncts) {
      for (const BaseState &d2 : i2.disjuncts) {
        BaseState r1 = fd_.baseDomain().renameVars(d1, {{t, t1}});
        BaseState r2 = fd_.baseDomain().renameVars(d2, {{t, t2}});
        BaseState m = fd_.baseDomain().meet(r1, r2);
        if (fd_.baseDomain().isBottom(m))
          continue;
        bitvector_detail::addConstraints(fd_.baseDomain(), m, {constraint});
        if (fd_.baseDomain().isBottom(m))
          continue;
        m = fd_.baseDomain().forgetVars(std::move(m), {t1, t2});
        if (!fd_.baseDomain().isBottom(m))
          out.disjuncts.push_back(std::move(m));
      }
    }
    return fd_.reduce(std::move(out));
  }

  /// Rule 20: `LazyWrap^{type}(i) = WRAP_{t}^{type}(i ⊓ C(B_d))`,
  /// where `d = DependentVoc_t(i) ⊆ V`.
  AbstractInt lazyWrap(const AbstractInt &i, const llvm::Value *t,
                       BitVectorWrapType type) const {
    return fd_.reduce(lazyWrapUnreducedInternal(i, t, type));
  }

  //--- Rules 21-22: Variable Lookup and Update -------------------------------

  /// Rule 21: `lookup(a, v') = π_{V ∪ {t}}(a ⊓ {t = v'})`.
  AbstractInt lookup(const Transformer &a, const llvm::Value *vPost,
                     const llvm::Value *t) const {
    if (fd_.isBottom(a) || !vPost)
      return fd_.bottom();
    std::set<const llvm::Value *> keep(preVars_.begin(), preVars_.end());
    keep.insert(t);
    AbstractInt out;
    for (BaseState d : a.disjuncts) {
      bitvector_detail::assignAffineUnwrapped(fd_.baseDomain(), d, t, vPost, 1,
                                              0);
      d = fd_.baseDomain().projectVars(std::move(d), keep);
      if (!fd_.baseDomain().isBottom(d))
        out.disjuncts.push_back(std::move(d));
    }
    return fd_.reduce(std::move(out));
  }

  /// Rule 22: `update(a, v', i) = RM_{v'}(a) ⊓ RM_{t}(i ⊓ {v' = t})`.
  Transformer update(const Transformer &a, const llvm::Value *vPost,
                     const AbstractInt &i, const llvm::Value *t) const {
    if (fd_.isBottom(a) || fd_.isBottom(i) || !vPost)
      return fd_.bottom();
    Transformer out;
    for (const BaseState &da : a.disjuncts) {
      BaseState aRm = fd_.baseDomain().forgetVars(da, {vPost});
      for (const BaseState &di : i.disjuncts) {
        BaseState iMapped = di;
        bitvector_detail::assignAffineUnwrapped(fd_.baseDomain(), iMapped,
                                                vPost, t, 1, 0);
        iMapped = fd_.baseDomain().forgetVars(std::move(iMapped), {t});
        BaseState combined = fd_.baseDomain().meet(aRm, iMapped);
        if (!fd_.baseDomain().isBottom(combined))
          out.disjuncts.push_back(std::move(combined));
      }
    }
    return fd_.reduce(std::move(out));
  }

  //--- Rules 1-11: Reinterpretation of L(ELang) ------------------------------

  /// Rules 8-11: `[[exp]]^#_{Expr} a`.
  AbstractInt evalExpr(const elang::Expr &expr, const Transformer &a,
                       const llvm::Value *t) const {
    switch (expr.kind) {
    case elang::Expr::Kind::Const:
      return constInt(expr.constant, t);
    case elang::Expr::Kind::Var: {
      const llvm::Value *vp = postVar(expr.var);
      return vp ? lookup(a, vp, t) : fd_.top();
    }
    case elang::Expr::Kind::Add:
      return add(evalExpr(*expr.lhs, a, t), evalExpr(*expr.rhs, a, t), t);
    case elang::Expr::Kind::Sub:
      return sub(evalExpr(*expr.lhs, a, t), evalExpr(*expr.rhs, a, t), t);
    case elang::Expr::Kind::Mul:
      return mult(evalExpr(*expr.lhs, a, t), evalExpr(*expr.rhs, a, t), t);
    }
    return fd_.top();
  }

  /// Rules 6-7: `[[stmt]]^#_{Stmt} a`.
  Transformer evalStmt(const elang::Stmt &stmt, const Transformer &a) const {
    if (fd_.isBottom(a) || !stmt.dst)
      return fd_.bottom();
    const llvm::Value *dstPost = postVar(stmt.dst);
    if (!dstPost)
      return a;
    const llvm::Value *t = pool_->createFresh("t_stmt", stmt.dst->getType());
    if (stmt.kind == elang::Stmt::Kind::Assign) {
      // Rule 6: lazy assignment — no WRAP.
      AbstractInt val = evalExpr(stmt.rhs, a, t);
      return update(a, dstPost, val, t);
    }
    // Rule 7: cast `v1 : t1 = v2 : t2`.
    // Downcast (`s(t1) <= s(t2)` with matching signedness) is lazy; upcast
    // (or sign-changing cast) calls `LazyWrap` using the source type `t2`
    // (preserving soundness: e.g., overflowing `int8` wraps modulo 2^8 before
    // widening to `int32`, per Simon & King [41] Section 6).
    const llvm::Value *srcPost = postVar(stmt.src);
    AbstractInt srcVal = srcPost ? lookup(a, srcPost, t) : fd_.top();
    if (stmt.dstType.bitWidth <= stmt.srcType.bitWidth &&
        stmt.dstType.isUnsigned == stmt.srcType.isUnsigned) {
      return update(a, dstPost, srcVal, t);
    }
    AbstractInt wrapped = lazyWrap(srcVal, t, stmt.srcType);
    return update(a, dstPost, wrapped, t);
  }

  /// Rules 3-5: `[[nxt]]^#_{Next}(a, l')`.
  /// Budget-K reduction of wrapped quadrants is deferred until AFTER branch
  /// comparison filtering so infeasible overflow quadrants are discarded before
  /// merging (critical for `K = 1` precision).
  Transformer evalNext(const elang::Next &nxt, const Transformer &a,
                       const std::string &goalLabel) const {
    if (fd_.isBottom(a))
      return fd_.bottom();
    if (nxt.kind == elang::Next::Kind::Jump) {
      // Rule 4
      return nxt.target == goalLabel ? a : fd_.bottom();
    }
    // Rule 5: conditional branch `if v op_type exp then jump l''; elseNext`.
    const llvm::Value *t =
        pool_->createFresh("t_cond", nxt.lhs->getType());
    const llvm::Value *lhsPost = postVar(nxt.lhs);
    AbstractInt rawLhs = lhsPost ? lookup(a, lhsPost, t) : fd_.top();
    AbstractInt rawRhs = evalExpr(nxt.rhs, a, t);
    AbstractInt vIntRaw = lazyWrapUnreducedInternal(rawLhs, t, nxt.type);
    AbstractInt expIntRaw = lazyWrapUnreducedInternal(rawRhs, t, nxt.type);
    if (vIntRaw.disjuncts.empty() || expIntRaw.disjuncts.empty())
      return fd_.bottom();

    // Update `a` with the wrapped post-state value `vInt` only when the
    // branch's comparison width matches `lhs`'s declared bit-width (so a
    // narrower comparison never corrupts upper bits of a wider variable).
    const bool sameWidth =
        lhsPost && nxt.type.bitWidth == typeOf(nxt.lhs).bitWidth;

    auto filterAndApply = [&](elang::CompareOp cmpOp) -> Transformer {
      if (cmpOp == elang::CompareOp::Ne) {
        Transformer lo = filterAndApplyBranch(a, lhsPost, sameWidth, vIntRaw,
                                              elang::CompareOp::Lt, expIntRaw,
                                              t);
        Transformer hi = filterAndApplyBranch(a, lhsPost, sameWidth, vIntRaw,
                                              elang::CompareOp::Gt, expIntRaw,
                                              t);
        Transformer merged;
        merged.disjuncts.reserve(lo.disjuncts.size() + hi.disjuncts.size());
        for (BaseState &d : lo.disjuncts)
          merged.disjuncts.push_back(std::move(d));
        for (BaseState &d : hi.disjuncts)
          merged.disjuncts.push_back(std::move(d));
        return fd_.reduce(std::move(merged));
      }
      return fd_.reduce(filterAndApplyBranch(a, lhsPost, sameWidth, vIntRaw,
                                             cmpOp, expIntRaw, t));
    };

    if (nxt.target == goalLabel)
      return filterAndApply(nxt.op);
    Transformer elseState = filterAndApply(elang::negateCompareOp(nxt.op));
    if (!nxt.elseNext || fd_.isBottom(elseState))
      return fd_.bottom();
    return evalNext(*nxt.elseNext, elseState, goalLabel);
  }

  /// Rules 1-2: `[[B -> B']]^#_{Block}`.
  Transformer reinterpretBlock(const elang::Block &block,
                               const std::string &succLabel) const {
    Transformer a = identity();
    for (const elang::Stmt &stmt : block.stmts) {
      a = evalStmt(stmt, a);
      if (fd_.isBottom(a))
        return a;
    }
    return evalNext(block.next, a, succLabel);
  }

  /// Reinterpret an LLVM CFG edge `transition` directly into a relational
  /// abstract transformer in `BVSFD_k[BaseDomain[V; V']]`.
  Transformer reinterpretLLVMTransition(const Transition &transition) const {
    if (transition.kind != TransitionKind::Edge || !transition.source)
      return identity();
    // Translate linear LLVM instructions & conditional branch into ELang steps
    // over the registered pre/post vocabulary.
    Transformer a = identity();
    auto asExpr = [&](const llvm::Value *v) -> std::optional<elang::Expr> {
      if (!v || bitvector_detail::isUndefOrPoison(v))
        return std::nullopt;
      if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
        if (ci->getBitWidth() == 1)
          return elang::Expr::makeConst(ci->isZero() ? 0 : 1);
        if (ci->getBitWidth() <= 64)
          return elang::Expr::makeConst(ci->getSExtValue());
        return std::nullopt;
      }
      if (postVar(v))
        return elang::Expr::makeVar(v);
      return std::nullopt;
    };

    bool active = transition.segmentStart == nullptr;
    for (const llvm::Instruction &inst : *transition.source) {
      if (!active && &inst == transition.segmentStart)
        active = true;
      if (!active)
        continue;
      if (transition.stopBefore && &inst == transition.stopBefore)
        break;
      if (llvm::isa<llvm::PHINode>(inst) ||
          (inst.isTerminator() && !llvm::isa<llvm::CallBase>(inst)))
        continue;
      const llvm::Value *dstPost = postVar(&inst);
      if (!dstPost)
        continue;

      if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
        auto e0 = asExpr(bo->getOperand(0));
        auto e1 = asExpr(bo->getOperand(1));
        if (e0 && e1) {
          if (bo->getOpcode() == llvm::Instruction::Add) {
            a = evalStmt(
                elang::Stmt::makeAssign(&inst, elang::Expr::makeAdd(*e0, *e1)),
                a);
            continue;
          }
          if (bo->getOpcode() == llvm::Instruction::Sub) {
            a = evalStmt(
                elang::Stmt::makeAssign(&inst, elang::Expr::makeSub(*e0, *e1)),
                a);
            continue;
          }
          if (bo->getOpcode() == llvm::Instruction::Mul) {
            a = evalStmt(
                elang::Stmt::makeAssign(&inst, elang::Expr::makeMul(*e0, *e1)),
                a);
            continue;
          }
          if (bo->getOpcode() == llvm::Instruction::Shl &&
              inst.getType()->isIntegerTy()) {
            const unsigned bw = inst.getType()->getIntegerBitWidth();
            if (const auto *c1 =
                    llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
              if (c1->getBitWidth() <= 64) {
                const int64_t sh = c1->getSExtValue();
                if (sh >= 0 && static_cast<unsigned>(sh) < bw && sh < 62) {
                  a = evalStmt(
                      elang::Stmt::makeAssign(
                          &inst,
                          elang::Expr::makeMul(
                              *e0, elang::Expr::makeConst(int64_t{1} << sh))),
                      a);
                  continue;
                }
              }
            }
          }
        }
      } else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(&inst)) {
        if (cast->getSrcTy()->isIntegerTy() && cast->getType()->isIntegerTy()) {
          const llvm::Value *src = cast->getOperand(0);
          const unsigned srcW = cast->getSrcTy()->getIntegerBitWidth();
          const unsigned dstW = cast->getType()->getIntegerBitWidth();
          auto eSrc = asExpr(src);
          if (eSrc && srcW >= 1 && srcW <= 64 && dstW >= 1 && dstW <= 64) {
            if (cast->getOpcode() == llvm::Instruction::Trunc) {
              a = evalStmt(elang::Stmt::makeAssign(&inst, *eSrc), a);
              continue;
            }
            if (cast->getOpcode() == llvm::Instruction::ZExt) {
              const llvm::Value *t =
                  pool_->createFresh("t_zext", inst.getType());
              AbstractInt val =
                  lazyWrap(evalExpr(*eSrc, a, t), t,
                           BitVectorWrapType::unsignedType(srcW));
              a = update(a, dstPost, val, t);
              continue;
            }
            if (cast->getOpcode() == llvm::Instruction::SExt) {
              const llvm::Value *t =
                  pool_->createFresh("t_sext", inst.getType());
              if (srcW == 1) {
                // In LLVM IR, `sext i1` maps `0 -> 0` and `1 -> -1`.
                AbstractInt bitVal =
                    lazyWrap(evalExpr(*eSrc, a, t), t,
                             BitVectorWrapType::unsignedType(1));
                AbstractInt negVal = mult(constInt(-1, t), bitVal, t);
                a = update(a, dstPost, negVal, t);
              } else {
                AbstractInt val =
                    lazyWrap(evalExpr(*eSrc, a, t), t,
                             BitVectorWrapType::signedType(srcW));
                a = update(a, dstPost, val, t);
              }
              continue;
            }
          }
        }
      }
      // Unhandled op: havoc post-state variable soundly.
      a = fd_.forgetVars(std::move(a), {dstPost});
    }

    if (transition.target && !transition.stopBefore) {
      if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(
              transition.source->getTerminator())) {
        if (br->isUnconditional()) {
          if (br->getSuccessor(0) != transition.target)
            return fd_.bottom();
        } else {
          const bool takesTrue = br->getSuccessor(0) == transition.target;
          const bool takesFalse = br->getSuccessor(1) == transition.target;
          if (!takesTrue && !takesFalse)
            return fd_.bottom();
          if (takesTrue != takesFalse) {
            if (const auto *ci =
                    llvm::dyn_cast<llvm::ConstantInt>(br->getCondition())) {
              if ((ci->isOne() && !takesTrue) || (ci->isZero() && takesTrue))
                return fd_.bottom();
            } else if (const auto *cmp =
                           llvm::dyn_cast<llvm::ICmpInst>(br->getCondition())) {
              const llvm::Value *lhs = cmp->getOperand(0);
              const llvm::Value *rhs = cmp->getOperand(1);
              if (!bitvector_detail::isUndefOrPoison(lhs) &&
                  !bitvector_detail::isUndefOrPoison(rhs) &&
                  lhs->getType()->isIntegerTy() &&
                  lhs->getType()->getIntegerBitWidth() <= 64) {
                auto pred =
                    takesTrue
                        ? cmp->getPredicate()
                        : llvm::ICmpInst::getInversePredicate(
                              cmp->getPredicate());
                if (!postVar(lhs) && postVar(rhs)) {
                  std::swap(lhs, rhs);
                  pred = llvm::ICmpInst::getSwappedPredicate(pred);
                }
                auto rhsExpr = asExpr(rhs);
                if (postVar(lhs) && rhsExpr) {
                  const unsigned w = lhs->getType()->getIntegerBitWidth();
                  // On 1-bit two's complement `{0, 1}` where `1` means `-1`,
                  // signed order is the reverse of unsigned order.
                  if (w == 1) {
                    if (pred == llvm::CmpInst::ICMP_SLT)
                      pred = llvm::CmpInst::ICMP_UGT;
                    else if (pred == llvm::CmpInst::ICMP_SLE)
                      pred = llvm::CmpInst::ICMP_UGE;
                    else if (pred == llvm::CmpInst::ICMP_SGT)
                      pred = llvm::CmpInst::ICMP_ULT;
                    else if (pred == llvm::CmpInst::ICMP_SGE)
                      pred = llvm::CmpInst::ICMP_ULE;
                  }
                  const bool isU = llvm::CmpInst::isUnsigned(pred) || w == 1;
                  elang::CompareOp op = elang::CompareOp::Eq;
                  switch (pred) {
                  case llvm::CmpInst::ICMP_EQ:
                    op = elang::CompareOp::Eq;
                    break;
                  case llvm::CmpInst::ICMP_NE:
                    op = elang::CompareOp::Ne;
                    break;
                  case llvm::CmpInst::ICMP_SLT:
                  case llvm::CmpInst::ICMP_ULT:
                    op = elang::CompareOp::Lt;
                    break;
                  case llvm::CmpInst::ICMP_SLE:
                  case llvm::CmpInst::ICMP_ULE:
                    op = elang::CompareOp::Le;
                    break;
                  case llvm::CmpInst::ICMP_SGT:
                  case llvm::CmpInst::ICMP_UGT:
                    op = elang::CompareOp::Gt;
                    break;
                  case llvm::CmpInst::ICMP_SGE:
                  case llvm::CmpInst::ICMP_UGE:
                    op = elang::CompareOp::Ge;
                    break;
                  default:
                    break;
                  }
                  elang::Next nxt = elang::Next::makeCondBranch(
                      lhs, op, BitVectorWrapType{w, isU}, *rhsExpr, "taken",
                      elang::Next::makeJump("other"));
                  a = evalNext(nxt, a, "taken");
                }
              }
            } else if (postVar(br->getCondition()) &&
                       br->getCondition()->getType()->isIntegerTy(1)) {
              elang::Next nxt = elang::Next::makeCondBranch(
                  br->getCondition(), elang::CompareOp::Eq,
                  BitVectorWrapType::unsignedType(1),
                  elang::Expr::makeConst(takesTrue ? 1 : 0), "taken",
                  elang::Next::makeJump("other"));
              a = evalNext(nxt, a, "taken");
            }
          }
        }
      }

      if (fd_.isBottom(a))
        return a;

      // Apply simultaneous incoming PHINodes in `transition.target`: evaluate
      // every incoming value against the pre-PHI transformer `a` into an
      // `AbstractInt` over `V ∪ {t}` before updating any post-state variable.
      if (transition.landsAtBlockEntry()) {
        struct PendingPhi {
          const llvm::Value *dstPost = nullptr;
          const llvm::Value *t = nullptr;
          std::optional<AbstractInt> value;
        };
        std::vector<PendingPhi> pendingPhis;
        for (const llvm::PHINode &phi : transition.target->phis()) {
          const llvm::Value *dstPost = postVar(&phi);
          if (!dstPost)
            continue;
          const llvm::Value *incoming =
              phi.getIncomingValueForBlock(transition.source);
          PendingPhi entry;
          entry.dstPost = dstPost;
          if (auto e = asExpr(incoming)) {
            entry.t = pool_->createFresh("t_phi", phi.getType());
            entry.value = evalExpr(*e, a, entry.t);
          }
          pendingPhis.push_back(std::move(entry));
        }
        for (const PendingPhi &entry : pendingPhis) {
          if (entry.value)
            a = update(a, entry.dstPost, *entry.value, entry.t);
          else
            a = fd_.forgetVars(std::move(a), {entry.dstPost});
          if (fd_.isBottom(a))
            return a;
        }
      }
    }
    return a;
  }

  //--- Relational Abstract Composition: a1 ∘ a2 (VMCAI'17 Section 3.1-3.2) ---

  /// Compose relational transformers `a1 ∘ a2` (execute `a2` first, then `a1`).
  /// When `eagerWrap == false` (default, lazy mode), no intermediate WRAP is
  /// performed on the matched vocabulary `V''`; when `eagerWrap == true`, all
  /// variables in `V''` are wrapped before matching (VMCAI'17 Section 3.1).
  Transformer compose(const Transformer &a1, const Transformer &a2,
                      bool eagerWrap = false) const {
    if (fd_.isBottom(a1) || fd_.isBottom(a2))
      return fd_.bottom();

    std::map<const llvm::Value *, const llvm::Value *> postToMid;
    std::map<const llvm::Value *, const llvm::Value *> preToMid;
    std::vector<const llvm::Value *> midVars;
    midVars.reserve(preVars_.size());
    for (const llvm::Value *v : preVars_) {
      const llvm::Value *mid = pool_->createFresh("mid", v->getType());
      postToMid[preToPost_.at(v)] = mid;
      preToMid[v] = mid;
      midVars.push_back(mid);
    }

    Transformer second = a2;
    if (eagerWrap) {
      for (const llvm::Value *v : preVars_) {
        const llvm::Value *vp = preToPost_.at(v);
        Transformer wrapped;
        for (const BaseState &d : second.disjuncts) {
          auto branches =
              bitvector_detail::wrapDisjuncts(fd_.baseDomain(), d, vp, typeOf(v));
          for (BaseState &b : branches)
            if (!fd_.baseDomain().isBottom(b))
              wrapped.disjuncts.push_back(std::move(b));
        }
        second = fd_.reduce(std::move(wrapped));
        if (fd_.isBottom(second))
          return fd_.bottom();
      }
    }

    Transformer out;
    for (const BaseState &d1 : a1.disjuncts) {
      BaseState r1 = fd_.baseDomain().renameVars(d1, preToMid);
      for (const BaseState &d2 : second.disjuncts) {
        BaseState r2 = fd_.baseDomain().renameVars(d2, postToMid);
        BaseState m = fd_.baseDomain().meet(r1, r2);
        if (fd_.baseDomain().isBottom(m))
          continue;
        m = fd_.baseDomain().forgetVars(std::move(m), midVars);
        if (!fd_.baseDomain().isBottom(m))
          out.disjuncts.push_back(std::move(m));
      }
    }
    return fd_.reduce(std::move(out));
  }

  Transformer composeLazy(const Transformer &a1, const Transformer &a2) const {
    return compose(a1, a2, /*eagerWrap=*/false);
  }
  Transformer composeEager(const Transformer &a1, const Transformer &a2) const {
    return compose(a1, a2, /*eagerWrap=*/true);
  }

private:
  AbstractInt lazyWrapUnreducedInternal(const AbstractInt &i,
                                        const llvm::Value *t,
                                        BitVectorWrapType type) const {
    if (fd_.isBottom(i))
      return fd_.bottom();
    std::set<const llvm::Value *> preSet(preVars_.begin(), preVars_.end());
    AbstractInt out;
    for (BaseState d : i.disjuncts) {
      auto deps =
          bitvector_detail::dependentVocabulary(fd_.baseDomain(), d, t);
      for (const llvm::Value *v : deps) {
        if (!preSet.count(v))
          continue;
        bitvector_detail::refineInterval(
            fd_.baseDomain(), d, v, bitvector_detail::wrapRange(typeOf(v)));
      }
      if (fd_.baseDomain().isBottom(d))
        continue;
      auto wrapped =
          bitvector_detail::wrapDisjuncts(fd_.baseDomain(), d, t, type);
      for (BaseState &w : wrapped)
        if (!fd_.baseDomain().isBottom(w))
          out.disjuncts.push_back(std::move(w));
    }
    return out;
  }

  /// Filter wrapped quadrants `(vIntRaw, expIntRaw)` against `cmpOp` (non-Ne)
  /// and update/meet into `a` without premature `K`-reduction.
  Transformer filterAndApplyBranch(const Transformer &a,
                                   const llvm::Value *lhsPost, bool sameWidth,
                                   const AbstractInt &vIntRaw,
                                   elang::CompareOp cmpOp,
                                   const AbstractInt &expIntRaw,
                                   const llvm::Value *t) const {
    const llvm::Value *t1 = pool_->createFresh("t_br1", t->getType());
    const llvm::Value *t2 = pool_->createFresh("t_br2", t->getType());
    LinearConstraint constraint;
    switch (cmpOp) {
    case elang::CompareOp::Eq:
      constraint.relation = LinearRelation::Equal;
      constraint.expression.terms[t1] = 1;
      constraint.expression.terms[t2] = -1;
      break;
    case elang::CompareOp::Le:
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t1] = 1;
      constraint.expression.terms[t2] = -1;
      break;
    case elang::CompareOp::Ge:
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t2] = 1;
      constraint.expression.terms[t1] = -1;
      break;
    case elang::CompareOp::Gt:
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t2] = 1;
      constraint.expression.terms[t1] = -1;
      constraint.expression.constant = 1;
      break;
    case elang::CompareOp::Lt:
      constraint.relation = LinearRelation::LessEqual;
      constraint.expression.terms[t1] = 1;
      constraint.expression.terms[t2] = -1;
      constraint.expression.constant = 1;
      break;
    case elang::CompareOp::Ne:
      return a;
    }

    Transformer out;
    for (const BaseState &d1 : vIntRaw.disjuncts) {
      BaseState r1 = fd_.baseDomain().renameVars(d1, {{t, t1}});
      for (const BaseState &d2 : expIntRaw.disjuncts) {
        BaseState r2 = fd_.baseDomain().renameVars(d2, {{t, t2}});
        BaseState m = fd_.baseDomain().meet(r1, r2);
        if (fd_.baseDomain().isBottom(m))
          continue;
        bitvector_detail::addConstraints(fd_.baseDomain(), m, {constraint});
        if (fd_.baseDomain().isBottom(m))
          continue;
        m = fd_.baseDomain().forgetVars(std::move(m), {t2});
        if (fd_.baseDomain().isBottom(m))
          continue;
        if (sameWidth && lhsPost) {
          bitvector_detail::assignAffineUnwrapped(fd_.baseDomain(), m, lhsPost,
                                                  t1, 1, 0);
          m = fd_.baseDomain().forgetVars(std::move(m), {t1});
          if (fd_.baseDomain().isBottom(m))
            continue;
          for (const BaseState &da : a.disjuncts) {
            BaseState aRm = fd_.baseDomain().forgetVars(da, {lhsPost});
            BaseState combined = fd_.baseDomain().meet(aRm, m);
            if (!fd_.baseDomain().isBottom(combined))
              out.disjuncts.push_back(std::move(combined));
          }
        } else {
          m = fd_.baseDomain().forgetVars(std::move(m), {t1});
          if (fd_.baseDomain().isBottom(m))
            continue;
          for (const BaseState &da : a.disjuncts) {
            BaseState combined = fd_.baseDomain().meet(da, m);
            if (!fd_.baseDomain().isBottom(combined))
              out.disjuncts.push_back(std::move(combined));
          }
        }
      }
    }
    return out;
  }

  DisjDomain fd_;
  std::shared_ptr<bitvector_detail::SyntheticBitVectorVarPool> pool_;
  std::vector<const llvm::Value *> preVars_;
  std::map<const llvm::Value *, BitVectorWrapType> varTypes_;
  std::map<const llvm::Value *, const llvm::Value *> preToPost_;
  std::map<const llvm::Value *, const llvm::Value *> postToPre_;
};

//===----------------------------------------------------------------------===//
// State-Level Lazy Bit-Precise LLVM Transfer for BVS and BVSFD
//===----------------------------------------------------------------------===//

namespace bitvector_detail {

inline bool isLazyArithmeticIntermediate(const llvm::Value *v) {
  if (!v)
    return false;
  if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(v)) {
    const unsigned opc = bo->getOpcode();
    return opc == llvm::Instruction::Add || opc == llvm::Instruction::Sub ||
           opc == llvm::Instruction::Mul || opc == llvm::Instruction::Shl;
  }
  if (const auto *trunc = llvm::dyn_cast<llvm::TruncInst>(v))
    return trunc->getType()->isIntegerTy();
  return false;
}

/// Sound state-level `LazyWrap^{type}` for an LLVM integer value:
/// bounds any untracked/unbounded source inputs (e.g. `Argument`, `LoadInst`,
/// `CallBase`) in `DependentVoc_target(state)` to their machine type range,
/// while never clamping unwrapped arithmetic intermediates or loop PHIs
/// (wrapping those instead if out-of-range).
template <typename BaseDomain>
std::vector<typename BaseDomain::State>
lazyWrapStateValue(const BaseDomain &base,
                   const typename BaseDomain::State &input,
                   const llvm::Value *value, BitVectorWrapType type,
                   std::size_t maxQuadrants = 16) {
  using State = typename BaseDomain::State;
  if (base.isBottom(input))
    return {};
  if (!value || !value->getType()->isIntegerTy() || !validWrapType(type))
    return {input};

  State bounded = input;
  auto deps = dependentVocabulary(base, bounded, value);
  for (const llvm::Value *dep : deps) {
    if (!dep || !dep->getType()->isIntegerTy())
      continue;
    const unsigned dw = dep->getType()->getIntegerBitWidth();
    if (!dw || dw > 64)
      continue;
    // Only conjoin input bounding constraints on genuine fresh machine-integer
    // inputs (function arguments, loads, calls) that are currently unbounded.
    if (isLazyArithmeticIntermediate(dep) || llvm::isa<llvm::PHINode>(dep))
      continue;
    if (!llvm::isa<llvm::Argument>(dep) && !llvm::isa<llvm::LoadInst>(dep) &&
        !llvm::isa<llvm::CallBase>(dep))
      continue;
    const Interval cur = queryInterval(base, bounded, dep);
    if (!cur.lo || !cur.hi) {
      refineInterval(base, bounded, dep, machine_integer::range(dw));
      if (base.isBottom(bounded))
        return {};
    }
  }
  // If `value` itself is a fresh unbounded input (Argument/Load/Call), bound
  // it to its signed machine range before wrapping (if wrapping to unsigned,
  // e.g. signed i8 arg compared unsigned, wrapping [-128, 127] to uint8 yields
  // the exact 2 quadrants [0, 127] and [128, 255]!).
  if (llvm::isa<llvm::Argument>(value) || llvm::isa<llvm::LoadInst>(value) ||
      llvm::isa<llvm::CallBase>(value)) {
    const unsigned vw = value->getType()->getIntegerBitWidth();
    const Interval cur = queryInterval(base, bounded, value);
    if (!cur.lo || !cur.hi) {
      refineInterval(base, bounded, value, machine_integer::range(vw));
      if (base.isBottom(bounded))
        return {};
    }
  }
  return wrapDisjuncts(base, bounded, value, type, maxQuadrants);
}

/// Apply `lazyWrapStateValue` to a list of disjuncts WITHOUT collapsing to
/// `maxK` yet (e.g. before filtering quadrants against a branch condition).
template <typename BaseDomain>
FiniteDisjunctiveState<typename BaseDomain::State>
lazyWrapUnreduced(const FiniteDisjunctiveDomain<BaseDomain> &fd,
                  const FiniteDisjunctiveState<typename BaseDomain::State> &in,
                  const llvm::Value *value, BitVectorWrapType type) {
  FiniteDisjunctiveState<typename BaseDomain::State> out;
  for (const auto &part : in.disjuncts) {
    auto branches = lazyWrapStateValue(fd.baseDomain(), part, value, type);
    for (auto &b : branches)
      if (!fd.baseDomain().isBottom(b))
        out.disjuncts.push_back(std::move(b));
  }
  return out;
}

/// Apply `lazyWrapStateValue` to a list of disjuncts and reduce to `maxK`.
template <typename BaseDomain>
FiniteDisjunctiveState<typename BaseDomain::State>
lazyWrapDisjuncts(const FiniteDisjunctiveDomain<BaseDomain> &fd,
                  const FiniteDisjunctiveState<typename BaseDomain::State> &in,
                  const llvm::Value *value, BitVectorWrapType type) {
  return fd.reduce(lazyWrapUnreduced(fd, in, value, type));
}

/// Apply a bit-precise comparison `lhs pred rhs` on a disjunctive state,
/// invoking `LazyWrap^{type}` before constraining (VMCAI'17 Rule 5 & Rule 19).
/// Crucially, budget-K reduction is deferred until AFTER filtering quadrants by
/// `pred` so infeasible overflow quadrants are discarded instead of polluting
/// feasible ones (vital for K = 1 `BVS` and multi-operand branches).
template <typename BaseDomain>
FiniteDisjunctiveState<typename BaseDomain::State>
assumeBitVectorComparison(
    const FiniteDisjunctiveDomain<BaseDomain> &fd,
    const FiniteDisjunctiveState<typename BaseDomain::State> &input,
    const llvm::ICmpInst &cmp, bool truthy,
    SyntheticBitVectorVarPool &tempPool) {
  using BaseState = typename BaseDomain::State;
  using DisjState = FiniteDisjunctiveState<BaseState>;

  if (fd.isBottom(input))
    return fd.bottom();
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  if (isUndefOrPoison(lhs) || isUndefOrPoison(rhs))
    return input;
  if (!lhs->getType()->isIntegerTy() ||
      lhs->getType()->getIntegerBitWidth() > 64) {
    return fd.assumeCondition(input, &cmp, truthy);
  }
  if ((llvm::isa<llvm::Constant>(lhs) && !llvm::isa<llvm::ConstantInt>(lhs)) ||
      (llvm::isa<llvm::Constant>(rhs) && !llvm::isa<llvm::ConstantInt>(rhs))) {
    return fd.assumeCondition(input, &cmp, truthy);
  }

  const unsigned w = lhs->getType()->getIntegerBitWidth();
  auto pred =
      truthy ? cmp.getPredicate()
             : llvm::ICmpInst::getInversePredicate(cmp.getPredicate());
  // On 1-bit two's complement `{0, 1}` where bit `1` represents signed `-1`,
  // signed order is the reverse of unsigned order (`-1 <_s 0` <=> `1 >_u 0`).
  if (w == 1) {
    if (pred == llvm::CmpInst::ICMP_SLT)
      pred = llvm::CmpInst::ICMP_UGT;
    else if (pred == llvm::CmpInst::ICMP_SLE)
      pred = llvm::CmpInst::ICMP_UGE;
    else if (pred == llvm::CmpInst::ICMP_SGT)
      pred = llvm::CmpInst::ICMP_ULT;
    else if (pred == llvm::CmpInst::ICMP_SGE)
      pred = llvm::CmpInst::ICMP_ULE;
  }
  const bool isUnsigned = llvm::CmpInst::isUnsigned(pred) || w == 1;
  const BitVectorWrapType wrapTy{w, isUnsigned};

  // For unsigned comparisons on signed carriers (w > 1), wrap temporary copies
  // `tL`, `tR` so we never corrupt the signed representation of `lhs`/`rhs`
  // for subsequent signed uses while still obtaining exact unsigned constraints!
  const bool useTempCopies = isUnsigned && w > 1;
  const llvm::Value *cmpLhs = lhs;
  const llvm::Value *cmpRhs = rhs;
  std::vector<const llvm::Value *> tempsToForget;

  DisjState cur = input;
  if (useTempCopies) {
    if (!llvm::isa<llvm::Constant>(lhs)) {
      const llvm::Value *tL = tempPool.createFresh("cmp_u_l", lhs->getType());
      tempsToForget.push_back(tL);
      for (BaseState &d : cur.disjuncts)
        assignAffineUnwrapped(fd.baseDomain(), d, tL, lhs, 1, 0);
      cur = lazyWrapUnreduced(fd, cur, tL, wrapTy);
      cmpLhs = tL;
    }
    if (!llvm::isa<llvm::Constant>(rhs)) {
      const llvm::Value *tR = tempPool.createFresh("cmp_u_r", rhs->getType());
      tempsToForget.push_back(tR);
      for (BaseState &d : cur.disjuncts)
        assignAffineUnwrapped(fd.baseDomain(), d, tR, rhs, 1, 0);
      cur = lazyWrapUnreduced(fd, cur, tR, wrapTy);
      cmpRhs = tR;
    }
  } else {
    if (!llvm::isa<llvm::Constant>(lhs))
      cur = lazyWrapUnreduced(fd, cur, lhs, wrapTy);
    if (!llvm::isa<llvm::Constant>(rhs))
      cur = lazyWrapUnreduced(fd, cur, rhs, wrapTy);
  }
  if (cur.disjuncts.empty())
    return fd.bottom();

  auto operandExpr = [&](const llvm::Value *v) -> LinearExpression {
    if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
      LinearExpression e;
      if (isUnsigned)
        e.constant = Integer::unsignedValue(ci->getZExtValue());
      else
        e.constant = Integer(ci->getSExtValue());
      return e;
    }
    return valueExpression(v);
  };

  auto applyLinearPredUnreduced = [&](const DisjState &src,
                                      llvm::CmpInst::Predicate p) -> DisjState {
    LinearExpression diff = operandExpr(cmpLhs);
    diff.add(operandExpr(cmpRhs), -1);
    LinearConstraint c;
    if (p == llvm::CmpInst::ICMP_EQ) {
      c.expression = std::move(diff);
      c.relation = LinearRelation::Equal;
    } else if (p == llvm::CmpInst::ICMP_SLT || p == llvm::CmpInst::ICMP_ULT) {
      diff.constant = diff.constant + 1; // lhs - rhs + 1 <= 0
      c.expression = std::move(diff);
      c.relation = LinearRelation::LessEqual;
    } else if (p == llvm::CmpInst::ICMP_SLE || p == llvm::CmpInst::ICMP_ULE) {
      c.expression = std::move(diff);
      c.relation = LinearRelation::LessEqual;
    } else if (p == llvm::CmpInst::ICMP_SGT || p == llvm::CmpInst::ICMP_UGT) {
      LinearExpression inv;
      inv.add(diff, -1);
      inv.constant = inv.constant + 1; // rhs - lhs + 1 <= 0
      c.expression = std::move(inv);
      c.relation = LinearRelation::LessEqual;
    } else if (p == llvm::CmpInst::ICMP_SGE || p == llvm::CmpInst::ICMP_UGE) {
      LinearExpression inv;
      inv.add(diff, -1); // rhs - lhs <= 0
      c.expression = std::move(inv);
      c.relation = LinearRelation::LessEqual;
    } else {
      return src;
    }
    DisjState res;
    for (BaseState d : src.disjuncts) {
      addConstraints(fd.baseDomain(), d, {c});
      if (!fd.baseDomain().isBottom(d))
        res.disjuncts.push_back(std::move(d));
    }
    return res;
  };

  DisjState refined;
  if (pred == llvm::CmpInst::ICMP_NE) {
    // VMCAI'17 Fig. 5 Rule 19: disjunctive split (lhs < rhs) ⊔ (lhs > rhs).
    const auto ltPred =
        isUnsigned ? llvm::CmpInst::ICMP_ULT : llvm::CmpInst::ICMP_SLT;
    const auto gtPred =
        isUnsigned ? llvm::CmpInst::ICMP_UGT : llvm::CmpInst::ICMP_SGT;
    DisjState lo = applyLinearPredUnreduced(cur, ltPred);
    DisjState hi = applyLinearPredUnreduced(cur, gtPred);
    refined.disjuncts.reserve(lo.disjuncts.size() + hi.disjuncts.size());
    for (BaseState &d : lo.disjuncts)
      refined.disjuncts.push_back(std::move(d));
    for (BaseState &d : hi.disjuncts)
      refined.disjuncts.push_back(std::move(d));
  } else {
    refined = applyLinearPredUnreduced(cur, pred);
  }

  if (!tempsToForget.empty() && !refined.disjuncts.empty() &&
      fd.baseDomain().supportsForget()) {
    for (BaseState &d : refined.disjuncts)
      d = fd.baseDomain().forgetVars(std::move(d), tempsToForget);
  }
  return fd.reduce(std::move(refined));
}

template <typename BaseDomain>
void wrapOperandIfOutOfRange(
    const FiniteDisjunctiveDomain<BaseDomain> &fd,
    FiniteDisjunctiveState<typename BaseDomain::State> &cur,
    const llvm::Value *op) {
  if (!op || llvm::isa<llvm::Constant>(op) || !op->getType()->isIntegerTy() ||
      fd.isBottom(cur))
    return;
  const unsigned bw = op->getType()->getIntegerBitWidth();
  if (!bw || bw > 64)
    return;
  const BaseDomain &base = fd.baseDomain();
  const Interval range = machine_integer::range(bw);
  const bool mayBeLazyUnwrapped =
      isLazyArithmeticIntermediate(op) || llvm::isa<llvm::PHINode>(op);
  bool needsWrap = false;
  for (const typename BaseDomain::State &d : cur.disjuncts) {
    const Interval iv = queryInterval(base, d, op);
    if (!iv.isBottom() && !intervalWithinRange(iv, range) &&
        (iv.lo || iv.hi || mayBeLazyUnwrapped ||
         !dependentVocabulary(base, d, op).empty())) {
      needsWrap = true;
      break;
    }
  }
  if (needsWrap)
    cur = lazyWrapDisjuncts(fd, cur, op, BitVectorWrapType::signedType(bw));
}

template <typename BaseDomain>
void wrapConditionTree(
    const FiniteDisjunctiveDomain<BaseDomain> &fd,
    FiniteDisjunctiveState<typename BaseDomain::State> &cur,
    const llvm::Value *root) {
  std::function<void(const llvm::Value *, unsigned)> walk =
      [&](const llvm::Value *v, unsigned depth) {
        if (!v || depth >= 8 || llvm::isa<llvm::Constant>(v) ||
            fd.isBottom(cur))
          return;
        if (v->getType()->isIntegerTy())
          wrapOperandIfOutOfRange(fd, cur, v);
        if (fd.isBottom(cur))
          return;
        if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(v)) {
          walk(cmp->getOperand(0), depth + 1);
          walk(cmp->getOperand(1), depth + 1);
        } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(v)) {
          walk(bo->getOperand(0), depth + 1);
          walk(bo->getOperand(1), depth + 1);
        } else if (const auto *sel = llvm::dyn_cast<llvm::SelectInst>(v)) {
          walk(sel->getCondition(), depth + 1);
          walk(sel->getTrueValue(), depth + 1);
          walk(sel->getFalseValue(), depth + 1);
        } else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(v)) {
          walk(cast->getOperand(0), depth + 1);
        }
      };
  walk(root, 0);
}

/// Sound bit-vector condition assumption for `BVS` / `BVSFD`: handles constant
/// booleans, undef/poison, direct integer `ICmpInst` via `LazyWrap`, and
/// compound conditions after wrapping any lazy integer operands in the tree.
template <typename BaseDomain>
FiniteDisjunctiveState<typename BaseDomain::State>
assumeBitVectorCondition(
    const FiniteDisjunctiveDomain<BaseDomain> &fd,
    const FiniteDisjunctiveState<typename BaseDomain::State> &input,
    const llvm::Value *condition, bool truthy = true) {
  if (fd.isBottom(input) || !condition || isUndefOrPoison(condition))
    return input;
  if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
    const bool condVal = !ci->isZero();
    return (condVal == truthy) ? input : fd.bottom();
  }
  const bool canLazy = SupportsLazyBitVectorTransfer<BaseDomain>::value &&
                       fd.baseDomain().supportsRename() &&
                       fd.baseDomain().supportsForget();
  if (canLazy) {
    if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
      if (cmp->getOperand(0)->getType()->isIntegerTy() &&
          cmp->getOperand(0)->getType()->getIntegerBitWidth() <= 64) {
        SyntheticBitVectorVarPool pool;
        return assumeBitVectorComparison(fd, input, *cmp, truthy, pool);
      }
    }
    auto prepared = input;
    wrapConditionTree(fd, prepared, condition);
    if (fd.isBottom(prepared))
      return fd.bottom();
    return fd.assumeCondition(prepared, condition, truthy);
  }
  return fd.assumeCondition(input, condition, truthy);
}

/// Lazy bit-precise LLVM CFG transition transfer used by `BVS<Base>` (`K = 1`)
/// and `BVSFD<Base, K>`.
///
/// For relational base domains supporting mathematical `shiftVar`,
/// `assignAffineUnwrapped`, and `addConstraints` (Octagon, Zone, PackedOctagon,
/// PackedZone):
/// - Linear arithmetic (`Add`, `Sub`, constant `Mul`/`Shl`) and `Trunc` execute
///   lazily over mathematical integers without premature havoc/wrapping
///   (VMCAI'17 Rules 6-7).
/// - Upcasts (`SExt`, `ZExt`) invoke `LazyWrap` on the source width/signedness
///   before extending (VMCAI'17 Rule 7).
/// - Conditional branches invoke `LazyWrap` with the predicate's exact
///   signedness before refining and split `!=` into `< ⊔ >` (Rules 5 & 19).
/// - Non-linear/memory/pointer instructions wrap any out-of-range integer
///   operands first, then delegate the single instruction to `base.post`.
template <typename BaseDomain>
FiniteDisjunctiveState<typename BaseDomain::State>
postBitVectorSound(
    const FiniteDisjunctiveDomain<BaseDomain> &fd,
    const Transition &transition,
    const FiniteDisjunctiveState<typename BaseDomain::State> &input) {
  using BaseState = typename BaseDomain::State;
  using DisjState = FiniteDisjunctiveState<BaseState>;

  if (fd.isBottom(input))
    return fd.bottom();
  if (transition.kind != TransitionKind::Edge || !transition.source)
    return input;

  const BaseDomain &base = fd.baseDomain();
  const bool canLazy = SupportsLazyBitVectorTransfer<BaseDomain>::value &&
                       base.supportsRename() && base.supportsForget();
  if (!canLazy) {
    // Generic fallback for non-relational / custom base domains.
    DisjState out;
    const auto values = transitionResults(transition);
    for (const BaseState &part : input.disjuncts) {
      DisjState cur{{base.post(transition, part)}};
      for (const llvm::Value *v : values) {
        if (!v || !v->getType()->isIntegerTy())
          continue;
        cur = lazyWrapDisjuncts(
            fd, cur, v,
            BitVectorWrapType::signedType(v->getType()->getIntegerBitWidth()));
      }
      for (BaseState &b : cur.disjuncts)
        if (!base.isBottom(b))
          out.disjuncts.push_back(std::move(b));
    }
    return fd.reduce(std::move(out));
  }

  SyntheticBitVectorVarPool tempPool;
  DisjState cur = input;

  auto wrapOperand = [&](const llvm::Value *op) {
    wrapOperandIfOutOfRange(fd, cur, op);
  };

  auto delegateSingleInst = [&](const llvm::Instruction &inst) {
    // Wrap any lazy unwrapped integer operands into Plasma's signed carrier
    // before handing off to `base.post`.
    for (const llvm::Use &u : inst.operands())
      wrapOperand(u.get());
    if (fd.isBottom(cur))
      return;
    Transition single = Transition::makeEdge(
        transition.id, transition.source, /*dst=*/nullptr,
        transition.sourceOrdinal, /*targetOrdinal=*/1, &inst,
        inst.getNextNode());
    DisjState next;
    for (const BaseState &d : cur.disjuncts) {
      BaseState after = base.post(single, d);
      if (!base.isBottom(after))
        next.disjuncts.push_back(std::move(after));
    }
    cur = fd.reduce(std::move(next));
  };

  // If this transition ends at a conditional BranchInst whose integer ICmp
  // condition is used exclusively by that branch, defer wrapping/filtering of
  // the ICmp to `assumeBitVectorComparison` at the terminator so infeasible
  // wrap quadrants are discarded BEFORE budget-K reduction (crucial for K = 1).
  const llvm::ICmpInst *deferredBranchCmp = nullptr;
  if (transition.target && !transition.stopBefore &&
      transition.landsAtBlockEntry()) {
    if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(
            transition.source->getTerminator())) {
      if (br->isConditional() && br->getSuccessor(0) != br->getSuccessor(1)) {
        if (const auto *cmp =
                llvm::dyn_cast<llvm::ICmpInst>(br->getCondition())) {
          const llvm::Value *lhs = cmp->getOperand(0);
          const llvm::Value *rhs = cmp->getOperand(1);
          const bool opaqueConst =
              (llvm::isa<llvm::Constant>(lhs) &&
               !llvm::isa<llvm::ConstantInt>(lhs)) ||
              (llvm::isa<llvm::Constant>(rhs) &&
               !llvm::isa<llvm::ConstantInt>(rhs));
          if (cmp->hasOneUse() && cmp->user_back() == br &&
              lhs->getType()->isIntegerTy() &&
              lhs->getType()->getIntegerBitWidth() <= 64 &&
              !isUndefOrPoison(lhs) && !isUndefOrPoison(rhs) && !opaqueConst) {
            deferredBranchCmp = cmp;
          }
        }
      }
    }
  }

  bool active = transition.segmentStart == nullptr;
  for (const llvm::Instruction &inst : *transition.source) {
    if (!active && &inst == transition.segmentStart)
      active = true;
    if (!active)
      continue;
    if (transition.stopBefore && &inst == transition.stopBefore)
      break;
    if (fd.isBottom(cur))
      return fd.bottom();
    if (llvm::isa<llvm::PHINode>(inst) ||
        (inst.isTerminator() && !llvm::isa<llvm::CallBase>(inst)))
      continue;
    if (&inst == deferredBranchCmp)
      continue;

    const llvm::Value *res = &inst;
    if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (inst.getType()->isIntegerTy()) {
        const unsigned bw = inst.getType()->getIntegerBitWidth();
        const unsigned opc = bo->getOpcode();
        if (bw > 1 && bw <= 64 &&
            (opc == llvm::Instruction::Add || opc == llvm::Instruction::Sub ||
             opc == llvm::Instruction::Mul || opc == llvm::Instruction::Shl)) {
          const llvm::Value *op0 = bo->getOperand(0);
          const llvm::Value *op1 = bo->getOperand(1);
          if (isUndefOrPoison(op0) || isUndefOrPoison(op1)) {
            cur = fd.forgetVars(std::move(cur), {res});
            continue;
          }
          const auto *c0 = llvm::dyn_cast<llvm::ConstantInt>(op0);
          const auto *c1 = llvm::dyn_cast<llvm::ConstantInt>(op1);
          auto fitS64 = [](const llvm::ConstantInt *ci) -> std::optional<int64_t> {
            if (!ci || ci->getBitWidth() > 64)
              return std::nullopt;
            return ci->getSExtValue();
          };
          const auto v0 = fitS64(c0);
          const auto v1 = fitS64(c1);
          const bool hasOpaqueConst =
              (llvm::isa<llvm::Constant>(op0) && !v0) ||
              (llvm::isa<llvm::Constant>(op1) && !v1);
          const bool selfRef = (res == op0 || res == op1);

          if (!hasOpaqueConst && !selfRef && opc == llvm::Instruction::Add) {
            if (v0 && v1) {
              const __int128 sum = static_cast<__int128>(*v0) + *v1;
              if (sum >= std::numeric_limits<int64_t>::min() &&
                  sum <= std::numeric_limits<int64_t>::max()) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, nullptr, 1,
                                        static_cast<int64_t>(sum));
                continue;
              }
            } else if (v1) {
              for (BaseState &d : cur.disjuncts)
                assignAffineUnwrapped(base, d, res, op0, 1, *v1);
              continue;
            } else if (v0) {
              for (BaseState &d : cur.disjuncts)
                assignAffineUnwrapped(base, d, res, op1, 1, *v0);
              continue;
            } else {
              // Lazy mathematical equality: res - op0 - op1 = 0, pre-tightened
              // with the relational sum interval of `op0 + op1`.
              LinearExpression eq;
              eq.terms[res] = 1;
              eq.terms[op0] = -1;
              eq.terms[op1] = -1;
              LinearConstraint c{std::move(eq), LinearRelation::Equal};
              DisjState next;
              for (BaseState d : cur.disjuncts) {
                const Interval relIv =
                    queryRelationalSumInterval(base, d, op0, op1);
                if (relIv.isBottom())
                  continue;
                d = forget(base, std::move(d), res);
                if (!relIv.isTop())
                  refineInterval(base, d, res, relIv);
                addConstraints(base, d, {c});
                if (!base.isBottom(d))
                  next.disjuncts.push_back(std::move(d));
              }
              cur = fd.reduce(std::move(next));
              continue;
            }
          } else if (!hasOpaqueConst && !selfRef &&
                     opc == llvm::Instruction::Sub) {
            if (v0 && v1) {
              const __int128 diff = static_cast<__int128>(*v0) - *v1;
              if (diff >= std::numeric_limits<int64_t>::min() &&
                  diff <= std::numeric_limits<int64_t>::max()) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, nullptr, 1,
                                        static_cast<int64_t>(diff));
                continue;
              }
            } else if (v1) {
              if (*v1 != std::numeric_limits<int64_t>::min()) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, op0, 1, -(*v1));
                continue;
              }
            } else if (v0) {
              for (BaseState &d : cur.disjuncts)
                assignAffineUnwrapped(base, d, res, op1, -1, *v0);
              continue;
            } else if (op0 == op1) {
              for (BaseState &d : cur.disjuncts)
                assignAffineUnwrapped(base, d, res, nullptr, 1, 0);
              continue;
            } else {
              // Lazy mathematical equality: res - op0 + op1 = 0, pre-tightened
              // with the relational difference interval of `op0 - op1`.
              LinearExpression eq;
              eq.terms[res] = 1;
              eq.terms[op0] = -1;
              eq.terms[op1] = 1;
              LinearConstraint c{std::move(eq), LinearRelation::Equal};
              DisjState next;
              for (BaseState d : cur.disjuncts) {
                const Interval relIv =
                    queryRelationalDiffInterval(base, d, op0, op1);
                if (relIv.isBottom())
                  continue;
                d = forget(base, std::move(d), res);
                if (!relIv.isTop())
                  refineInterval(base, d, res, relIv);
                addConstraints(base, d, {c});
                if (!base.isBottom(d))
                  next.disjuncts.push_back(std::move(d));
              }
              cur = fd.reduce(std::move(next));
              continue;
            }
          } else if (!hasOpaqueConst && !selfRef &&
                     opc == llvm::Instruction::Mul && (v0 || v1)) {
            if (v0 && v1) {
              const __int128 prod = static_cast<__int128>(*v0) * (*v1);
              if (prod >= std::numeric_limits<int64_t>::min() &&
                  prod <= std::numeric_limits<int64_t>::max()) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, nullptr, 1,
                                        static_cast<int64_t>(prod));
                continue;
              }
            } else {
              const int64_t k = v0 ? *v0 : *v1;
              const llvm::Value *other = v0 ? op1 : op0;
              if (k == 0) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, nullptr, 1, 0);
                continue;
              }
              if (k == 1 || k == -1) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, other, k == 1 ? 1 : -1,
                                        0);
                continue;
              }
              LinearExpression eq;
              eq.terms[res] = 1;
              eq.terms[other] = -Integer(k);
              LinearConstraint c{std::move(eq), LinearRelation::Equal};
              DisjState next;
              for (BaseState d : cur.disjuncts) {
                d = forget(base, std::move(d), res);
                addConstraints(base, d, {c});
                if (!base.isBottom(d))
                  next.disjuncts.push_back(std::move(d));
              }
              cur = fd.reduce(std::move(next));
              continue;
            }
          } else if (!hasOpaqueConst && !selfRef &&
                     opc == llvm::Instruction::Shl && v1 && *v1 >= 0 &&
                     static_cast<unsigned>(*v1) < bw && *v1 < 62) {
            const int64_t factor = int64_t{1} << *v1;
            if (v0) {
              const __int128 prod = static_cast<__int128>(*v0) * factor;
              if (prod >= std::numeric_limits<int64_t>::min() &&
                  prod <= std::numeric_limits<int64_t>::max()) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, nullptr, 1,
                                        static_cast<int64_t>(prod));
                continue;
              }
            } else {
              if (factor == 1) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, res, op0, 1, 0);
                continue;
              }
              LinearExpression eq;
              eq.terms[res] = 1;
              eq.terms[op0] = -Integer(factor);
              LinearConstraint c{std::move(eq), LinearRelation::Equal};
              DisjState next;
              for (BaseState d : cur.disjuncts) {
                d = forget(base, std::move(d), res);
                addConstraints(base, d, {c});
                if (!base.isBottom(d))
                  next.disjuncts.push_back(std::move(d));
              }
              cur = fd.reduce(std::move(next));
              continue;
            }
          }
        }
        // Any remaining Add/Sub/Mul/Shl (e.g., variable*variable Mul, variable
        // Shl, i1 arithmetic, `sub x, INT64_MIN`, or constant int64 overflow)
        // MUST use StrictWrapping rather than delegating to `base.post`, which
        // may trust `nsw`/`nuw` flags under AssumeNoUB.
        if (bw >= 1 && bw <= 64 &&
            (opc == llvm::Instruction::Add || opc == llvm::Instruction::Sub ||
             opc == llvm::Instruction::Mul || opc == llvm::Instruction::Shl)) {
          wrapOperand(bo->getOperand(0));
          wrapOperand(bo->getOperand(1));
          if (fd.isBottom(cur))
            return fd.bottom();
          DisjState next;
          for (BaseState d : cur.disjuncts) {
            const Interval iv =
                machine_integer::transfer(
                    inst,
                    [&](const llvm::Value *v) {
                      return queryInterval(base, d, v);
                    },
                    WrapPolicy::StrictWrapping)
                    .value_or(Interval::top());
            if (iv.isBottom())
              continue;
            d = forget(base, std::move(d), res);
            if (!iv.isTop())
              refineInterval(base, d, res, iv);
            if (!base.isBottom(d))
              next.disjuncts.push_back(std::move(d));
          }
          cur = fd.reduce(std::move(next));
          continue;
        }
      }
    } else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(&inst)) {
      if (cast->getSrcTy()->isIntegerTy() && cast->getType()->isIntegerTy()) {
        const unsigned srcW = cast->getSrcTy()->getIntegerBitWidth();
        const unsigned dstW = cast->getType()->getIntegerBitWidth();
        const llvm::Value *src = cast->getOperand(0);
        if (isUndefOrPoison(src)) {
          cur = fd.forgetVars(std::move(cur), {res});
          continue;
        }
        const bool opaqueSrcConst =
            llvm::isa<llvm::Constant>(src) && !llvm::isa<llvm::ConstantInt>(src);
        if (!opaqueSrcConst && res != src && srcW >= 1 && srcW <= 64 &&
            dstW >= 1 && dstW <= 64) {
          if (cast->getOpcode() == llvm::Instruction::Trunc) {
            // VMCAI'17 Rule 7: downcast is lazy (no wrap yet).
            for (BaseState &d : cur.disjuncts)
              assignAffineUnwrapped(base, d, res, src, 1, 0);
            continue;
          }
          if (cast->getOpcode() == llvm::Instruction::ZExt) {
            // VMCAI'17 Rule 7: upcast copies to `res` and applies `LazyWrap`
            // with unsigned source width so `src` is preserved while `res`
            // receives the exact unsigned quadrants.
            for (BaseState &d : cur.disjuncts)
              assignAffineUnwrapped(base, d, res, src, 1, 0);
            cur = lazyWrapDisjuncts(fd, cur, res,
                                    BitVectorWrapType::unsignedType(srcW));
            continue;
          }
          if (cast->getOpcode() == llvm::Instruction::SExt) {
            for (BaseState &d : cur.disjuncts)
              assignAffineUnwrapped(base, d, res, src, 1, 0);
            if (srcW == 1) {
              // In LLVM IR, `sext i1` maps `0 -> 0` and `1 -> -1`.
              cur = lazyWrapDisjuncts(fd, cur, res,
                                      BitVectorWrapType::unsignedType(1));
              for (BaseState &d : cur.disjuncts)
                assignAffineUnwrapped(base, d, res, res, -1, 0);
            } else {
              cur = lazyWrapDisjuncts(fd, cur, res,
                                      BitVectorWrapType::signedType(srcW));
            }
            continue;
          }
        }
      }
    }

    delegateSingleInst(inst);

    // Sound relational monotonicity tightening after constant division/right
    // shift on wrapped operands: for `x >= 0` and positive divisor/shift,
    // `0 <= res <= x` (and for signed `x <= 0`, `x <= res <= 0`).
    if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      const unsigned opc = bo->getOpcode();
      if ((opc == llvm::Instruction::SDiv || opc == llvm::Instruction::UDiv ||
           opc == llvm::Instruction::AShr || opc == llvm::Instruction::LShr) &&
          inst.getType()->isIntegerTy() &&
          inst.getType()->getIntegerBitWidth() > 1 &&
          inst.getType()->getIntegerBitWidth() <= 64) {
        const llvm::Value *op0 = bo->getOperand(0);
        const auto *c1 = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1));
        const unsigned bw = inst.getType()->getIntegerBitWidth();
        bool validConst = false;
        if (c1 && !llvm::isa<llvm::Constant>(op0) && op0 != res) {
          if (opc == llvm::Instruction::SDiv)
            validConst = c1->getSExtValue() >= 1;
          else if (opc == llvm::Instruction::UDiv)
            validConst = c1->getZExtValue() >= 1;
          else
            validConst = c1->getZExtValue() < bw;
        }
        if (validConst) {
          const Interval signedRange = machine_integer::range(bw);
          DisjState tightened;
          for (BaseState d : cur.disjuncts) {
            const Interval xIv = queryInterval(base, d, op0);
            if (xIv.lo && *xIv.lo >= 0 && xIv.hi && signedRange.hi &&
                *xIv.hi <= *signedRange.hi) {
              LinearExpression le;
              le.terms[res] = 1;
              le.terms[op0] = -1; // res - op0 <= 0
              addConstraints(base, d,
                             {LinearConstraint{le, LinearRelation::LessEqual}});
            } else if ((opc == llvm::Instruction::SDiv ||
                        opc == llvm::Instruction::AShr) &&
                       xIv.hi && *xIv.hi <= 0 && xIv.lo && signedRange.lo &&
                       *xIv.lo >= *signedRange.lo) {
              LinearExpression le;
              le.terms[op0] = 1;
              le.terms[res] = -1; // op0 - res <= 0
              addConstraints(base, d,
                             {LinearConstraint{le, LinearRelation::LessEqual}});
            }
            if (!base.isBottom(d))
              tightened.disjuncts.push_back(std::move(d));
          }
          cur = fd.reduce(std::move(tightened));
        }
      }
    }
  }

  if (fd.isBottom(cur))
    return fd.bottom();

  // Function-exit ReturnInst slot binding (`&F->getEntryBlock()`): when exiting
  // a procedure (`!transition.target && !transition.stopBefore &&
  // targetOrdinal == 0`), wrap any lazy return value and delegate a
  // terminator-only transition to `base.post` so multi-return summaries and
  // interprocedural `postReturn` observe the exact return slot.
  if (!transition.target && !transition.stopBefore &&
      transition.targetOrdinal == 0) {
    if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
            transition.source->getTerminator())) {
      if (ret->getNumOperands() > 0) {
        wrapOperand(ret->getReturnValue());
        if (fd.isBottom(cur))
          return fd.bottom();
        Transition retEdge = Transition::makeEdge(
            transition.id, transition.source, /*dst=*/nullptr,
            transition.sourceOrdinal, /*targetOrdinal=*/0, ret, nullptr);
        DisjState next;
        for (const BaseState &d : cur.disjuncts) {
          BaseState after = base.post(retEdge, d);
          if (!base.isBottom(after))
            next.disjuncts.push_back(std::move(after));
        }
        return fd.reduce(std::move(next));
      }
    }
  }

  // Terminator edge refinement & incoming PHIs when leaving `source`.
  if (transition.target && !transition.stopBefore &&
      transition.landsAtBlockEntry()) {
    const llvm::Instruction *term = transition.source->getTerminator();
    bool handledEdge = false;
    if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term)) {
      if (br->isConditional()) {
        if (br->getSuccessor(0) == br->getSuccessor(1)) {
          if (br->getSuccessor(0) != transition.target)
            return fd.bottom();
          handledEdge = true;
        } else {
          const bool takesTrue = br->getSuccessor(0) == transition.target;
          const bool takesFalse = br->getSuccessor(1) == transition.target;
          if (!takesTrue && !takesFalse)
            return fd.bottom();
          if (const auto *cmp =
                  llvm::dyn_cast<llvm::ICmpInst>(br->getCondition())) {
            if (cmp->getOperand(0)->getType()->isIntegerTy() &&
                cmp->getOperand(0)->getType()->getIntegerBitWidth() <= 64) {
              cur = assumeBitVectorComparison(fd, cur, *cmp, takesTrue,
                                              tempPool);
              if (cmp == deferredBranchCmp && !fd.isBottom(cur)) {
                for (BaseState &d : cur.disjuncts)
                  assignAffineUnwrapped(base, d, cmp, nullptr, 1,
                                        takesTrue ? 1 : 0);
              }
              handledEdge = true;
            }
          }
        }
      } else {
        if (br->getSuccessor(0) != transition.target)
          return fd.bottom();
        handledEdge = true;
      }
    } else if (const auto *inv = llvm::dyn_cast_or_null<llvm::InvokeInst>(term)) {
      if (inv->getNormalDest() != transition.target &&
          inv->getUnwindDest() != transition.target)
        return fd.bottom();
      // InvokeInst call transfer already ran in the instruction loop above;
      // proceed directly to incoming PHI transfer for `transition.target`.
      handledEdge = true;
    }

    if (!handledEdge) {
      // Delegate non-integer branch / switch / compound-condition refinement to
      // `base.post` on the terminator edge, wrapping any out-of-range integer
      // condition operands and incoming integer PHI values first so `base.post`
      // never observes unwrapped lazy values.
      if (const auto *sw = llvm::dyn_cast_or_null<llvm::SwitchInst>(term))
        wrapConditionTree(fd, cur, sw->getCondition());
      else if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term))
        if (br->isConditional())
          wrapConditionTree(fd, cur, br->getCondition());
      for (const llvm::PHINode &phi : transition.target->phis()) {
        if (phi.getType()->isIntegerTy() &&
            phi.getType()->getIntegerBitWidth() <= 64) {
          wrapOperand(phi.getIncomingValueForBlock(transition.source));
        }
      }
      if (fd.isBottom(cur))
        return fd.bottom();
      Transition edgeOnly = Transition::makeEdge(
          transition.id, transition.source, transition.target,
          transition.sourceOrdinal, transition.targetOrdinal, term, nullptr);
      DisjState next;
      for (const BaseState &d : cur.disjuncts) {
        BaseState after = base.post(edgeOnly, d);
        if (!base.isBottom(after))
          next.disjuncts.push_back(std::move(after));
      }
      return fd.reduce(std::move(next));
    }

    if (fd.isBottom(cur))
      return fd.bottom();

    // Apply incoming PHIs in `transition.target`:
    //   - Pointer PHIs delegate via `base.post` on an empty terminator edge?
    //     No: handle integer PHIs with unwrapped affine copy (preserving lazy
    //     bounds!) and if any pointer PHIs exist, delegate PHI transfer via
    //     `base.post` only if no integer PHI needs unwrapped values, OR apply
    //     integer PHIs right after pointer PHIs!
    std::vector<const llvm::PHINode *> intPhis;
    std::vector<const llvm::Value *> nonIntPhis;
    for (const llvm::PHINode &phi : transition.target->phis()) {
      if (phi.getType()->isIntegerTy() &&
          phi.getType()->getIntegerBitWidth() <= 64)
        intPhis.push_back(&phi);
      else
        nonIntPhis.push_back(&phi);
    }

    // Snapshot pre-edge values of integer PHIs that are read by incoming edges
    // so simultaneous PHI semantics are preserved.
    std::map<const llvm::Value *, const llvm::Value *> phiSnapshots;
    std::vector<const llvm::Value *> snapshotTemps;
    for (const llvm::PHINode *phi : intPhis) {
      const llvm::Value *snap = tempPool.createFresh("phi_snap", phi->getType());
      phiSnapshots[phi] = snap;
      snapshotTemps.push_back(snap);
      for (BaseState &d : cur.disjuncts)
        assignAffineUnwrapped(base, d, snap, phi, 1, 0);
    }

    if (!nonIntPhis.empty()) {
      // Ensure integer condition operands and incoming integer PHI values are
      // wrapped before `base.post` executes the terminator edge for non-integer
      // (pointer) PHI transfer.
      if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term)) {
        if (br->isConditional())
          wrapConditionTree(fd, cur, br->getCondition());
      }
      for (const llvm::PHINode *phi : intPhis) {
        const llvm::Value *incoming =
            phi->getIncomingValueForBlock(transition.source);
        wrapOperand(incoming);
      }
      if (fd.isBottom(cur))
        return fd.bottom();
      // Let `base.post` handle pointer/non-int PHIs on a terminator-only edge
      // (avoiding re-executing an InvokeInst terminator; for InvokeInst, havoc
      // non-int PHIs soundly rather than retaining stale values).
      const llvm::Instruction *phiSegStart =
          llvm::isa_and_nonnull<llvm::InvokeInst>(term) ? nullptr : term;
      if (phiSegStart) {
        Transition phiEdge = Transition::makeEdge(
            transition.id, transition.source, transition.target,
            transition.sourceOrdinal, transition.targetOrdinal, phiSegStart,
            nullptr);
        DisjState next;
        for (const BaseState &d : cur.disjuncts) {
          BaseState after = base.post(phiEdge, d);
          if (!base.isBottom(after))
            next.disjuncts.push_back(std::move(after));
        }
        cur = fd.reduce(std::move(next));
        if (fd.isBottom(cur))
          return fd.bottom();
      } else {
        cur = fd.forgetVars(std::move(cur), nonIntPhis);
      }
    }

    for (const llvm::PHINode *phi : intPhis) {
      const llvm::Value *incoming =
          phi->getIncomingValueForBlock(transition.source);
      if (!incoming || isUndefOrPoison(incoming) ||
          (llvm::isa<llvm::Constant>(incoming) &&
           !llvm::isa<llvm::ConstantInt>(incoming))) {
        cur = fd.forgetVars(std::move(cur), {phi});
        continue;
      }
      auto sit = phiSnapshots.find(incoming);
      const llvm::Value *src = sit == phiSnapshots.end() ? incoming : sit->second;
      for (BaseState &d : cur.disjuncts)
        assignAffineUnwrapped(base, d, phi, src, 1, 0);
    }

    if (!snapshotTemps.empty() && base.supportsForget())
      cur = fd.forgetVars(std::move(cur), snapshotTemps);
  }

  return fd.reduce(std::move(cur));
}

/// Sound interprocedural call transfer for `BVS` / `BVSFD`: wraps any lazy
/// unwrapped integer actual arguments before delegating `base.postCall`.
template <typename BaseDomain>
FiniteDisjunctiveState<typename BaseDomain::State>
postCallBitVectorSound(
    const FiniteDisjunctiveDomain<BaseDomain> &fd,
    const Transition &transition,
    const FiniteDisjunctiveState<typename BaseDomain::State> &caller) {
  using BaseState = typename BaseDomain::State;
  using DisjState = FiniteDisjunctiveState<BaseState>;
  if (fd.isBottom(caller))
    return fd.bottom();

  DisjState prepared = caller;
  const BaseDomain &base = fd.baseDomain();
  if constexpr (SupportsLazyBitVectorTransfer<BaseDomain>::value) {
    if (transition.call && base.supportsRename() && base.supportsForget()) {
      for (const llvm::Value *arg : transition.call->args()) {
        if (!arg || llvm::isa<llvm::Constant>(arg) ||
            !arg->getType()->isIntegerTy())
          continue;
        const unsigned bw = arg->getType()->getIntegerBitWidth();
        if (!bw || bw > 64)
          continue;
        const Interval range = machine_integer::range(bw);
        const bool mayBeLazy =
            isLazyArithmeticIntermediate(arg) || llvm::isa<llvm::PHINode>(arg);
        bool needsWrap = false;
        for (const BaseState &d : prepared.disjuncts) {
          const Interval iv = queryInterval(base, d, arg);
          if (!iv.isBottom() && !intervalWithinRange(iv, range) &&
              (iv.lo || iv.hi || mayBeLazy ||
               !dependentVocabulary(base, d, arg).empty())) {
            needsWrap = true;
            break;
          }
        }
        if (needsWrap) {
          prepared = lazyWrapDisjuncts(fd, prepared, arg,
                                       BitVectorWrapType::signedType(bw));
          if (fd.isBottom(prepared))
            return fd.bottom();
        }
      }
    }
  }
  DisjState out;
  for (const BaseState &d : prepared.disjuncts) {
    BaseState next = base.postCall(transition, d);
    if (!base.isBottom(next))
      out.disjuncts.push_back(std::move(next));
  }
  return fd.reduce(std::move(out));
}

/// Sound interprocedural return transfer for `BVS` / `BVSFD`: wraps any lazy
/// unwrapped integer return values in `summary` before delegating
/// `base.postReturn`.
template <typename BaseDomain>
FiniteDisjunctiveState<typename BaseDomain::State>
postReturnBitVectorSound(
    const FiniteDisjunctiveDomain<BaseDomain> &fd,
    const Transition &transition,
    const FiniteDisjunctiveState<typename BaseDomain::State> &caller,
    const FiniteDisjunctiveState<typename BaseDomain::State> &summary) {
  using BaseState = typename BaseDomain::State;
  using DisjState = FiniteDisjunctiveState<BaseState>;
  if (fd.isBottom(caller) || fd.isBottom(summary))
    return fd.bottom();

  DisjState preparedSummary = summary;
  const BaseDomain &base = fd.baseDomain();
  if constexpr (SupportsLazyBitVectorTransfer<BaseDomain>::value) {
    if (transition.callee && transition.callee->getReturnType()->isIntegerTy() &&
        base.supportsRename() && base.supportsForget()) {
      const unsigned bw =
          transition.callee->getReturnType()->getIntegerBitWidth();
      if (bw >= 1 && bw <= 64) {
        const Interval range = machine_integer::range(bw);
        std::set<const llvm::Value *> retVals;
        for (const llvm::BasicBlock &bb : *transition.callee) {
          if (const auto *ret =
                  llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator())) {
            if (const llvm::Value *rv = ret->getReturnValue())
              if (!llvm::isa<llvm::Constant>(rv) && rv->getType()->isIntegerTy())
                retVals.insert(rv);
          }
        }
        for (const llvm::Value *rv : retVals) {
          const bool mayBeLazy =
              isLazyArithmeticIntermediate(rv) || llvm::isa<llvm::PHINode>(rv);
          bool needsWrap = false;
          for (const BaseState &d : preparedSummary.disjuncts) {
            const Interval iv = queryInterval(base, d, rv);
            if (!iv.isBottom() && !intervalWithinRange(iv, range) &&
                (iv.lo || iv.hi || mayBeLazy ||
                 !dependentVocabulary(base, d, rv).empty())) {
              needsWrap = true;
              break;
            }
          }
          if (needsWrap) {
            preparedSummary = lazyWrapDisjuncts(
                fd, preparedSummary, rv, BitVectorWrapType::signedType(bw));
            if (fd.isBottom(preparedSummary))
              return fd.bottom();
          }
        }
      }
    }
  }
  DisjState out;
  for (const BaseState &c : caller.disjuncts) {
    for (const BaseState &s : preparedSummary.disjuncts) {
      BaseState next = base.postReturn(transition, c, s);
      if (!base.isBottom(next))
        out.disjuncts.push_back(std::move(next));
    }
  }
  return fd.reduce(std::move(out));
}

/// Sound wrapped interval query for a possibly unwrapped lazy state:
/// if `value`'s mathematical interval lies outside its signed machine type
/// range, wraps it soundly via `ConstantRange` / `wrapQuadrants` so external
/// property checkers always observe sound machine-integer bounds.
inline Interval wrapQueryIntervalToSigned(const Interval &raw,
                                          const llvm::Value *value) {
  if (raw.isBottom() || !value || !value->getType()->isIntegerTy())
    return raw;
  const unsigned bw = value->getType()->getIntegerBitWidth();
  if (!bw || bw > 64)
    return raw;
  const Interval range = machine_integer::range(bw);
  if (intervalWithinRange(raw, range))
    return raw;
  if (!raw.lo || !raw.hi)
    return range;
  const Integer lo(*raw.lo), hi(*raw.hi);
  if (hi - lo + 1 >= Integer::powerOfTwo(bw))
    return range;
  return machine_integer::fromRange(llvm::ConstantRange::getNonEmpty(
      lo.bits(bw), hi.bits(bw) + 1));
}

} // namespace bitvector_detail

} // namespace plasma
} // namespace lotus
