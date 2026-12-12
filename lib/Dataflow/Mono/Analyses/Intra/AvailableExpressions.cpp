/*
 * Available Expressions Analysis (Forward, must-analysis)
 *
 * An expression e is "available" at program point p if every path from the
 * function entry to p evaluates e and does not subsequently redefine any
 * operand of e.  This is a forward, intersection-based (must) analysis.
 *
 * Author: rainoftime
 */
#include "Dataflow/Mono/Analyses/Intra/AvailableExpressions.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Instructions.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/Domains/AvailableExpressionsDomain.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/IntraSolver.h"

#include <map>
#include <vector>

using namespace llvm;

namespace mono {

namespace {

static void collectComputedExpressions(Instruction *Inst,
                                       SmallVectorImpl<AvailableExpression> &Out) {
  Out.clear();
  if (auto *BinOp = dyn_cast<BinaryOperator>(Inst)) {
    SmallVector<Value *, 2> Ops{BinOp->getOperand(0), BinOp->getOperand(1)};
    Out.emplace_back(BinOp->getOpcode(), Ops);
  } else if (auto *Cast = dyn_cast<CastInst>(Inst)) {
    SmallVector<Value *, 1> Ops{Cast->getOperand(0)};
    Out.emplace_back(Cast->getOpcode(), Ops);
  } else if (auto *Cmp = dyn_cast<CmpInst>(Inst)) {
    SmallVector<Value *, 2> Ops{Cmp->getOperand(0), Cmp->getOperand(1)};
    Out.emplace_back(Cmp->getOpcode(), Ops);
  }
}

struct AvailInstEffects {
  SmallVector<uint32_t, 1> GenExprs;
  SmallVector<uint32_t, 4> KillExprs;
};

class FastAvailableExprProblem final
    : public IntraMonoProblem<detail::IndexedBitSetAnalysisTypes> {
public:
  FastAvailableExprProblem(Function *F, unsigned NumExprs,
                           llvm::DenseMap<Instruction *, AvailInstEffects> Effects)
      : IntraMonoProblem<detail::IndexedBitSetAnalysisTypes>(
            {F}, nullptr,
            detail::IndexedBitSetDomain(NumExprs, /*FillBottom=*/true)),
        NumExprs(NumExprs), Effects(std::move(Effects)) {}

  ::dataflow::controlflow::FlowDirection direction() const override {
    return ::dataflow::controlflow::FlowDirection::Forward;
  }

  mono_container_t normalFlow(Instruction *Inst,
                              const mono_container_t &In) override {
    mono_container_t Out = In;
    auto It = Effects.find(Inst);
    if (It == Effects.end()) {
      return Out;
    }
    const auto &Eff = It->second;
    for (uint32_t EIdx : Eff.KillExprs) {
      Out.reset(EIdx);
    }
    for (uint32_t EIdx : Eff.GenExprs) {
      Out.set(EIdx);
    }
    return Out;
  }

  std::unordered_map<Instruction *, mono_container_t> initialSeeds() override {
    std::unordered_map<Instruction *, mono_container_t> Seeds;
    auto *F = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (F == nullptr || F->empty()) {
      return Seeds;
    }
    Seeds[&F->getEntryBlock().front()] = llvm::BitVector(NumExprs, false);
    return Seeds;
  }

  const llvm::DenseMap<Instruction *, AvailInstEffects> &getEffects() const {
    return Effects;
  }

private:
  unsigned NumExprs;
  llvm::DenseMap<Instruction *, AvailInstEffects> Effects;
};

} // namespace

std::unique_ptr<DataFlowResult> runIntraMonoAvailableExpressions(Function *F) {
  if (F == nullptr || F->isDeclaration()) {
    return nullptr;
  }

  std::map<AvailableExpression, uint32_t> ExprToId;
  std::vector<Instruction *> ExprRepInst;
  llvm::DenseMap<Value *, SmallVector<uint32_t, 4>> ValueToUsingExprs;
  llvm::DenseMap<Instruction *, AvailInstEffects> Effects;
  Effects.reserve(F->getInstructionCount());

  SmallVector<AvailableExpression, 2> TempExprs;
  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      collectComputedExpressions(&Inst, TempExprs);
      if (!TempExprs.empty()) {
        auto &Eff = Effects[&Inst];
        for (const auto &Expr : TempExprs) {
          auto Res = ExprToId.emplace(
              Expr, static_cast<uint32_t>(ExprRepInst.size()));
          uint32_t Id = Res.first->second;
          if (Res.second) {
            ExprRepInst.push_back(&Inst);
            for (Value *Op : Expr.Operands) {
              auto &List = ValueToUsingExprs[Op];
              if (List.empty() || List.back() != Id) {
                List.push_back(Id);
              }
            }
          }
          Eff.GenExprs.push_back(Id);
        }
      }
    }
  }

  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      if (Inst.getType()->isVoidTy()) {
        continue;
      }
      auto It = ValueToUsingExprs.find(&Inst);
      if (It != ValueToUsingExprs.end()) {
        Effects[&Inst].KillExprs = It->second;
      }
    }
  }

  FastAvailableExprProblem Problem(
      F, static_cast<unsigned>(ExprRepInst.size()), std::move(Effects));
  IntraMonoSolver<detail::IndexedBitSetAnalysisTypes> Solver(Problem);
  Solver.solve();

  const auto &EffectsMap = Problem.getEffects();
  auto Result = std::make_unique<DataFlowResult>();
  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      auto *I = &Inst;
      const auto &SolverIn = Solver.getInResultsAt(I);
      const auto &SolverOut = Solver.getOutResultsAt(I);

      auto &InSet = Result->IN(I);
      for (int Id = SolverIn.find_first(); Id >= 0;
           Id = SolverIn.find_next(Id)) {
        InSet.insert(ExprRepInst[static_cast<size_t>(Id)]);
      }

      auto &OutSet = Result->OUT(I);
      for (int Id = SolverOut.find_first(); Id >= 0;
           Id = SolverOut.find_next(Id)) {
        OutSet.insert(ExprRepInst[static_cast<size_t>(Id)]);
      }

      auto EffIt = EffectsMap.find(I);
      if (EffIt != EffectsMap.end()) {
        const auto &Eff = EffIt->second;
        if (!Eff.GenExprs.empty()) {
          Result->GEN(I).insert(I);
        }
        for (uint32_t KId : Eff.KillExprs) {
          if (SolverIn.test(KId)) {
            Result->KILL(I).insert(ExprRepInst[KId]);
          }
        }
      }
    }
  }

  return Result;
}

} // namespace mono
