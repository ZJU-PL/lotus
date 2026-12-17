//===-- Verification/Plasma/Memory/ReferenceBounds.cpp --------------------===//
//
// Reconstruct CLAM-style (allocation size, byte offset) ghosts at an access.
// Keep alternatives separate until both 0 <= offset and offset + bytes <= size
// have been proved. All ghost arithmetic is mathematical; machine expressions
// are expanded only when no wrap is known.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Memory/ReferenceBounds.h"

#include "llvm/ADT/MapVector.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"

#include "Verification/Plasma/Checker/NativePropertyRunner.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"

namespace lotus::plasma::detail {
namespace {

using namespace llvm;

using Dominators =
    std::unordered_map<const Function *, std::unique_ptr<DominatorTree>>;

// A GEP index is signed, but allocation and access lengths are unsigned.
// Keep the two views distinct until a non-negative range is established.
using Symbol = std::pair<const Value *, bool>;
using Expr = LinearExpressionT<Symbol>;

Expr constant(Integer n) {
  Expr e;
  e.constant = n;
  return e;
}

struct Path {
  std::vector<const GEPOperator *> geps;
  std::map<const Value *, bool> selections;
  std::map<const BasicBlock *, const BasicBlock *> predecessors;
  std::map<const Function *, const CallBase *> calls;

  const Value *resolve(const Value *v) const {
    for (unsigned n = 0; n < 16; ++n) {
      if (const auto *arg = dyn_cast<Argument>(v)) {
        auto it = calls.find(arg->getParent());
        if (it == calls.end())
          break;
        v = it->second->getArgOperand(arg->getArgNo());
      } else if (const auto *sel = dyn_cast<SelectInst>(v)) {
        auto it = selections.find(sel->getCondition());
        if (it == selections.end())
          break;
        v = it->second ? sel->getTrueValue() : sel->getFalseValue();
      } else if (const auto *phi = dyn_cast<PHINode>(v)) {
        auto it = predecessors.find(phi->getParent());
        if (it == predecessors.end())
          break;
        v = phi->getIncomingValueForBlock(it->second);
      } else {
        break;
      }
    }
    return v;
  }
};

class Proof {
  const INativeBlockStateStepper &state_;
  const Instruction &access_;
  const DataLayout &dl_;
  Dominators &trees_;
  ArrayRef<const Function *> entries_;
  uint64_t fixedBytes_;
  const Value *dynamicBytes_;
  unsigned pathsLeft_ = 48;
  unsigned expressionsLeft_ = 0;
  SmallVector<Expr, 8> guards_;

  DominatorTree &dominators(const Function *f) {
    auto &dt = trees_[f];
    if (!dt)
      dt = std::make_unique<DominatorTree>(*const_cast<Function *>(f));
    return *dt;
  }

  Interval range(const Value *v) {
    const unsigned bw = v->getType()->getIntegerBitWidth();
    Interval limits = machine_integer::range(bw);
    if (bw == 1)
      return {-1, 0, false};
    const auto *arg = dyn_cast<Argument>(v);
    const auto *inst = dyn_cast<Instruction>(v);
    if ((arg && arg->getParent() == access_.getFunction()) ||
        (inst && inst->getFunction() == access_.getFunction() &&
         dominators(inst->getFunction()).dominates(inst, &access_))) {
      auto bounded = limits.intersect(state_.queryInterval(v));
      if (!bounded.isBottom())
        return bounded;
    }
    return limits;
  }

  // Exact upper bound over the Cartesian product of scalar intervals. The two
  // views of a symbol are related by U(x) = S(x) + (S(x) < 0 ? 2^w : 0).
  Integer upper(const Expr &expr) {
    Integer sum = expr.constant;
    for (auto it = expr.terms.begin(); it != expr.terms.end();) {
      const Value *v = it->first.first;
      Integer s = 0, u = 0;
      do {
        (it->first.second ? u : s) = it->second;
        ++it;
      } while (it != expr.terms.end() && it->first.first == v);
      const Interval iv = range(v);
      const auto slope = s + u;
      auto maxOn = [&](int64_t lo, int64_t hi) {
        return slope * (slope >= 0 ? hi : lo);
      };
      if (*iv.lo >= 0) {
        sum = sum + maxOn(*iv.lo, *iv.hi);
      } else {
        auto negative =
            maxOn(*iv.lo, std::min<int64_t>(*iv.hi, -1)) +
            u * Integer::powerOfTwo(v->getType()->getIntegerBitWidth());
        sum = sum +
              (*iv.hi < 0 ? negative : std::max(negative, maxOn(0, *iv.hi)));
      }
    }
    return sum;
  }

  bool nonPositive(const Expr &goal) {
    if (upper(goal) <= 0)
      return true;
    // Discharge a scaled inequality by subtracting a non-negative multiple
    // of a dominating guard. The residual must hold for the entire interval.
    for (const Expr &guard : guards_) {
      for (const auto &[sym, coeff] : guard.terms) {
        auto found = goal.terms.find(sym);
        if (found == goal.terms.end())
          found = goal.terms.find({sym.first, !sym.second});
        if (found == goal.terms.end() || (found->second > 0) != (coeff > 0))
          continue;
        Expr residual;
        residual.add(goal, abs(coeff));
        residual.add(guard, -abs(found->second));
        if (upper(residual) <= 0)
          return true;
      }
    }
    return false;
  }

  bool fits(const Expr &e, unsigned bits, bool isUnsigned) {
    Integer bound = Integer::powerOfTwo(isUnsigned ? bits : bits - 1);
    Expr low, high = e;
    low.add(e, -1);
    if (!isUnsigned)
      low.constant = low.constant - bound;
    high.constant = high.constant - bound + 1;
    return nonPositive(low) && nonPositive(high);
  }

  std::optional<Expr> scalar(const Value *v, bool isUnsigned, const Path &path,
                             unsigned depth = 0) {
    if (!expressionsLeft_ || depth > 16)
      return std::nullopt;
    --expressionsLeft_;
    v = path.resolve(v);
    if (!v->getType()->isIntegerTy() || isa<UndefValue>(v))
      return std::nullopt;
    unsigned bits = v->getType()->getIntegerBitWidth();
    if (bits > 64)
      return std::nullopt;
    if (auto *ci = dyn_cast<ConstantInt>(v))
      return constant(isUnsigned ? Integer::unsignedValue(ci->getZExtValue())
                                 : Integer(ci->getSExtValue()));
    if (auto *cast = dyn_cast<CastInst>(v)) {
      if (isa<ZExtInst>(cast))
        return scalar(cast->getOperand(0), true, path, depth + 1);
      if (isa<SExtInst>(cast) && !isUnsigned)
        return scalar(cast->getOperand(0), false, path, depth + 1);
    }
    if (auto *op = dyn_cast<BinaryOperator>(v)) {
      unsigned code = op->getOpcode();
      if (code == Instruction::Add || code == Instruction::Sub ||
          code == Instruction::Mul || code == Instruction::Shl) {
        auto a = scalar(op->getOperand(0), isUnsigned, path, depth + 1);
        auto b = scalar(op->getOperand(1), isUnsigned, path, depth + 1);
        if (!a || !b)
          return std::nullopt;
        Expr e;
        bool affine = true;
        if (code == Instruction::Add || code == Instruction::Sub) {
          e = *a;
          e.add(*b, code == Instruction::Add ? 1 : -1);
        } else if (code == Instruction::Mul && b->terms.empty()) {
          e.add(*a, b->constant);
        } else if (code == Instruction::Mul && a->terms.empty()) {
          e.add(*b, a->constant);
        } else if (code == Instruction::Shl && b->terms.empty() &&
                   b->constant >= 0 && b->constant < bits) {
          e.add(*a, Integer::powerOfTwo(b->constant.uint64()));
        } else {
          affine = false;
        }
        if (affine &&
            ((isUnsigned ? op->hasNoUnsignedWrap() : op->hasNoSignedWrap()) ||
             fits(e, bits, isUnsigned)))
          return e;
      }
    }
    Expr leaf;
    leaf.terms[{v, isUnsigned}] = 1;
    return leaf;
  }

  void guard(const Value *v, bool truth, const Path &path, unsigned depth = 0) {
    if (guards_.size() >= 16 || depth >= 6)
      return;
    if (auto *op = dyn_cast<BinaryOperator>(v)) {
      if ((op->getOpcode() == Instruction::And && truth) ||
          (op->getOpcode() == Instruction::Or && !truth)) {
        guard(op->getOperand(0), truth, path, depth + 1);
        guard(op->getOperand(1), truth, path, depth + 1);
      }
      return;
    }
    const auto *cmp = dyn_cast<ICmpInst>(v);
    if (!cmp || !cmp->getOperand(0)->getType()->isIntegerTy())
      return;
    auto pred = truth ? cmp->getPredicate() : cmp->getInversePredicate();
    const bool uns = CmpInst::isUnsigned(pred);
    auto a = scalar(cmp->getOperand(0), uns, path);
    auto b = scalar(cmp->getOperand(1), uns, path);
    if (!a || !b)
      return;
    if (pred == ICmpInst::ICMP_NE) {
      // Nonzero means U(x) >= 1, even if x is negative in the signed view.
      const auto *zero = dyn_cast<ConstantInt>(cmp->getOperand(1));
      if (zero && zero->isZero()) {
        if (auto x = scalar(cmp->getOperand(0), true, path)) {
          Expr e = constant(1);
          e.add(*x, -1);
          guards_.push_back(std::move(e));
        }
      }
      return;
    }
    if (pred == ICmpInst::ICMP_SGT || pred == ICmpInst::ICMP_SGE ||
        pred == ICmpInst::ICMP_UGT || pred == ICmpInst::ICMP_UGE)
      std::swap(a, b);
    a->add(*b, -1);
    if (pred == ICmpInst::ICMP_EQ) {
      Expr reverse;
      reverse.add(*a, -1);
      guards_.push_back(std::move(reverse));
    } else if (!CmpInst::isTrueWhenEqual(pred)) {
      a->constant = a->constant + 1;
    }
    guards_.push_back(std::move(*a));
  }

  void dominatingGuards(const Instruction &site, const Path &path) {
    auto &dt = dominators(site.getFunction());
    auto *node = dt.getNode(site.getParent());
    for (unsigned hops = 0; node && hops < 32 && guards_.size() < 16;
         node = node->getIDom(), ++hops) {
      const BasicBlock *bb = node->getBlock();
      if (auto *br = dyn_cast<BranchInst>(bb->getTerminator())) {
        if (br->isConditional() && br->getSuccessor(0) != br->getSuccessor(1)) {
          for (unsigned i = 0; i != 2; ++i)
            if (dt.dominates(BasicBlockEdge(bb, br->getSuccessor(i)),
                             site.getParent()))
              guard(br->getCondition(), i == 0, path);
        }
      }
      // Avoid rescanning the entire block for each load/store in a long BB.
      auto it = bb == site.getParent() ? site.getIterator() : bb->end();
      for (unsigned n = 0; n != 32 && it != bb->begin(); ++n)
        if (auto *assume = dyn_cast<AssumeInst>(&*--it))
          guard(assume->getArgOperand(0), true, path);
    }
  }

  std::optional<Expr> objectSize(const Value *root, const Path &path) {
    if (const auto *global = dyn_cast<GlobalVariable>(root)) {
      if (!global->hasInitializer() || global->isInterposable() ||
          global->hasExternalWeakLinkage())
        return std::nullopt;
      auto bytes = dl_.getTypeAllocSize(global->getValueType());
      if (!bytes.isScalable())
        return constant(Integer::unsignedValue(bytes.getFixedSize()));
    }
    if (const auto *arg = dyn_cast<Argument>(root)) {
      if (uint64_t bound = arg->getDereferenceableBytes())
        return constant(Integer::unsignedValue(bound));
    }
    const Value *count = nullptr;
    uint64_t stride = 1;
    if (const auto *alloc = dyn_cast<AllocaInst>(root)) {
      auto width = dl_.getTypeAllocSize(alloc->getAllocatedType());
      if (width.isScalable())
        return std::nullopt;
      stride = width.getFixedSize();
      count = alloc->getArraySize();
    } else if (const auto *cb = dyn_cast<CallBase>(root)) {
      auto *fn = cb->getCalledFunction();
      if (!fn)
        return std::nullopt;
      StringRef name = fn->getName();
      Attribute sizeAttr = cb->getFnAttr(Attribute::AllocSize);
      if (!sizeAttr.isValid())
        sizeAttr = fn->getFnAttribute(Attribute::AllocSize);
      const Value *factor = nullptr;
      if (sizeAttr.isValid()) {
        auto args = sizeAttr.getAllocSizeArgs();
        if (args.first >= cb->arg_size() ||
            (args.second && *args.second >= cb->arg_size()))
          return std::nullopt;
        count = cb->getArgOperand(args.first);
        if (args.second)
          factor = cb->getArgOperand(*args.second);
      } else if (fn->isDeclaration() && !cb->isNoBuiltin()) {
        if (name == "malloc" && cb->arg_size() == 1)
          count = cb->getArgOperand(0);
        else if ((name == "realloc" || name == "aligned_alloc") &&
                 cb->arg_size() == 2)
          count = cb->getArgOperand(1);
        else if (name == "calloc" && cb->arg_size() == 2) {
          count = cb->getArgOperand(0);
          factor = cb->getArgOperand(1);
        }
      }
      if (factor) {
        if (!isa<ConstantInt>(factor))
          std::swap(count, factor);
        auto *ci = dyn_cast<ConstantInt>(factor);
        if (!ci || ci->getBitWidth() > 64)
          return std::nullopt;
        stride = ci->getZExtValue();
      }
    }
    if (!count)
      return std::nullopt;
    auto n = scalar(count, true, path);
    if (!n)
      return std::nullopt;
    Expr size;
    size.add(*n, Integer::unsignedValue(stride));
    if (!fits(size, dl_.getPointerSizeInBits(0), true))
      return std::nullopt;
    return size;
  }

  bool provePath(const Value *root, const Path &path) {
    // Don't compute dominators or symbolic constraints for unknown bases.
    if (!isa<AllocaInst>(root) && !isa<GlobalVariable>(root) &&
        !isa<CallBase>(root) && !isa<Argument>(root))
      return false;
    guards_.clear();
    expressionsLeft_ = 256;
    dominatingGuards(access_, path);
    for (auto &[fn, call] : path.calls)
      dominatingGuards(*call, path);
    for (auto &[cond, truth] : path.selections)
      guard(cond, truth, path);
    auto size = objectSize(root, path);
    if (!size)
      return false;
    Expr bytes = constant(Integer::unsignedValue(fixedBytes_));
    if (dynamicBytes_) {
      auto n = scalar(dynamicBytes_, true, path);
      if (!n)
        return false;
      bytes = *n;
    }
    // collectOffset represents the GEP displacement modulo its *index*
    // width, which may differ from the module's pointer width.
    const unsigned width = dl_.getIndexSizeInBits(0);
    if (!width || width > 64)
      return false;
    Expr offset;
    for (auto it = path.geps.rbegin(); it != path.geps.rend(); ++it) {
      MapVector<Value *, APInt> variables;
      APInt c(width, 0);
      if (!(*it)->collectOffset(dl_, width, variables, c))
        return false;
      Expr delta = constant(c.getSExtValue());
      for (const auto &[v, scale] : variables) {
        auto idx = scalar(v, false, path);
        if (!idx || !fits(*idx, width, false))
          return false;
        delta.add(*idx, scale.getSExtValue());
      }
      if (!fits(delta, width, false))
        return false;
      offset.add(delta);
      if (!fits(offset, width, false))
        return false;
    }
    Expr underflow;
    underflow.add(offset, -1);
    if (!nonPositive(underflow))
      return false;
    Expr excess = offset;
    excess.add(bytes);
    excess.add(*size, -1);
    return nonPositive(excess);
  }

  bool follow(const Value *ptr, Path path) {
    if (!pathsLeft_ || !ptr || !ptr->getType()->isPointerTy() ||
        ptr->getType()->getPointerAddressSpace() != 0)
      return false;
    --pathsLeft_;
    if (const auto *cast = dyn_cast<BitCastOperator>(ptr))
      return follow(cast->getOperand(0), std::move(path));
    if (const auto *gep = dyn_cast<GEPOperator>(ptr)) {
      path.geps.push_back(gep);
      return follow(gep->getPointerOperand(), std::move(path));
    }
    if (const auto *sel = dyn_cast<SelectInst>(ptr)) {
      const auto *cond = sel->getCondition();
      if (isa<UndefValue>(cond))
        return false;
      auto [it, added] = path.selections.emplace(cond, true);
      if (!added)
        return follow(it->second ? sel->getTrueValue() : sel->getFalseValue(),
                      std::move(path));
      if (!follow(sel->getTrueValue(), path))
        return false;
      it->second = false;
      return follow(sel->getFalseValue(), std::move(path));
    }
    if (const auto *phi = dyn_cast<PHINode>(ptr)) {
      const auto *join = phi->getParent();
      if (path.predecessors.count(join) || phi->getNumIncomingValues() == 0)
        return false;
      for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
        const auto *pred = phi->getIncomingBlock(i);
        // Never equate two dynamic instances of a loop-carried SSA name.
        if (isPotentiallyReachable(join, pred))
          return false;
        path.predecessors[join] = pred;
        if (!follow(phi->getIncomingValue(i), path))
          return false;
      }
      return true;
    }
    if (const auto *arg = dyn_cast<Argument>(ptr)) {
      const auto *fn = arg->getParent();
      if (entries_.empty() || !fn->getParent()->isMaterialized() ||
          !fn->hasLocalLinkage() || fn->use_empty() || arg->hasByValAttr() ||
          llvm::is_contained(entries_, fn))
        return arg->getDereferenceableBytes() && provePath(ptr, path);
      if (path.calls.count(fn))
        return false;
      for (const Use &use : fn->uses()) {
        const auto *call = dyn_cast<CallBase>(use.getUser());
        if (!call || !call->isCallee(&use) || call->getCalledFunction() != fn ||
            call->getFunctionType() != fn->getFunctionType() ||
            call->getFunction() == access_.getFunction() ||
            path.calls.count(call->getFunction()))
          return false;
        // Actuals for the scalar length and pointer must be renamed together.
        path.calls[fn] = call;
        if (!follow(call->getArgOperand(arg->getArgNo()), path))
          return false;
      }
      return true;
    }
    return provePath(ptr, path);
  }

public:
  Proof(const Instruction &access, uint64_t fixedBytes,
        const Value *dynamicBytes, const INativeBlockStateStepper &state,
        ArrayRef<const Function *> entries, Dominators &trees)
      : state_(state), access_(access),
        dl_(access.getModule()->getDataLayout()), trees_(trees),
        entries_(entries), fixedBytes_(fixedBytes),
        dynamicBytes_(dynamicBytes) {}

  bool check(const Value *ptr) { return follow(ptr, {}); }
};

} // namespace

ReferenceBounds::ReferenceBounds() = default;
ReferenceBounds::~ReferenceBounds() = default;

bool ReferenceBounds::provesInBounds(
    const llvm::Instruction &access, const llvm::Value *ptr,
    uint64_t fixedBytes, const llvm::Value *dynamicBytes,
    const INativeBlockStateStepper &stepper,
    llvm::ArrayRef<const llvm::Function *> entries) {
  return Proof(access, fixedBytes, dynamicBytes, stepper, entries, dominators_)
      .check(ptr);
}

} // namespace lotus::plasma::detail
