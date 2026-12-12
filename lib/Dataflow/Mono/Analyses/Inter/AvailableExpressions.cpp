#include "Dataflow/Mono/Analyses/Inter/AvailableExpressions.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/InterSolver.h"

#include <map>
#include <vector>

namespace mono {
namespace {

void collectComputedExpressions(llvm::Instruction *Inst,
                                llvm::SmallVectorImpl<AvailableExpression> &Out) {
  Out.clear();
  if (auto *Op = llvm::dyn_cast_or_null<llvm::BinaryOperator>(Inst)) {
    llvm::SmallVector<llvm::Value *, 2> Operands{Op->getOperand(0),
                                                 Op->getOperand(1)};
    Out.emplace_back(Op->getOpcode(), Operands);
  } else if (auto *Cast = llvm::dyn_cast_or_null<llvm::CastInst>(Inst)) {
    llvm::SmallVector<llvm::Value *, 1> Operands{Cast->getOperand(0)};
    Out.emplace_back(Cast->getOpcode(), Operands);
  } else if (auto *Cmp = llvm::dyn_cast_or_null<llvm::CmpInst>(Inst)) {
    llvm::SmallVector<llvm::Value *, 2> Operands{Cmp->getOperand(0),
                                                 Cmp->getOperand(1)};
    Out.emplace_back(Cmp->getOpcode(), Operands);
  }
}

struct InterAvailEffects {
  llvm::SmallVector<uint32_t, 1> GenExprs;
  llvm::SmallVector<uint32_t, 4> KillExprs;
};

class FastInterAvailableExpressionsProblem final
    : public detail::IndexedBitSetProblemBase<
          InterMonoProblem<detail::IndexedBitSetAnalysisTypes>> {
public:
  FastInterAvailableExpressionsProblem(
      llvm::Function *Entry, unsigned NumExprs,
      llvm::DenseMap<llvm::Instruction *, InterAvailEffects> Effects)
      : detail::IndexedBitSetProblemBase<
            InterMonoProblem<detail::IndexedBitSetAnalysisTypes>>(
            {Entry}, nullptr,
            detail::IndexedBitSetDomain(NumExprs, /*FillBottom=*/true)),
        NumExprs(NumExprs), Effects(std::move(Effects)) {}

  void applyNormalFlow(llvm::Instruction *Inst, mono_container_t &Out) const {
    if (Inst == nullptr) {
      return;
    }
    auto It = Effects.find(Inst);
    if (It == Effects.end()) {
      return;
    }
    for (uint32_t KIdx : It->second.KillExprs) {
      Out.reset(KIdx);
    }
    for (uint32_t GIdx : It->second.GenExprs) {
      Out.set(GIdx);
    }
  }

  mono_container_t normalFlow(llvm::Instruction *Inst,
                              const mono_container_t &In) override {
    auto Out = In;
    applyNormalFlow(Inst, Out);
    return Out;
  }

  void normalFlowInPlace(llvm::Instruction *Inst, const mono_container_t &In,
                         mono_container_t &Out) override {
    Out = In;
    applyNormalFlow(Inst, Out);
  }

  mono_container_t callFlow(llvm::Instruction *, llvm::Function *,
                            const mono_container_t &In) override {
    return In;
  }

  mono_container_t returnFlow(llvm::Instruction *, llvm::Function *,
                              llvm::Instruction *, llvm::Instruction *,
                              const mono_container_t &In) override {
    return In;
  }

  mono_container_t callToRetFlow(llvm::Instruction *, llvm::Instruction *,
                                 llvm::ArrayRef<llvm::Function *>,
                                 const mono_container_t &In) override {
    return In;
  }

  std::unordered_map<llvm::Instruction *, mono_container_t>
  initialSeeds() override {
    std::unordered_map<llvm::Instruction *, mono_container_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry != nullptr && !Entry->empty()) {
      Seeds[&Entry->getEntryBlock().front()] = llvm::BitVector(NumExprs, false);
    }
    return Seeds;
  }

private:
  unsigned NumExprs;
  llvm::DenseMap<llvm::Instruction *, InterAvailEffects> Effects;
};

} // namespace

std::unique_ptr<InterMonoAvailableExpressionsResult>
runInterMonoAvailableExpressions(llvm::Function *Entry) {
  if (Entry == nullptr || Entry->isDeclaration()) {
    return nullptr;
  }

  std::map<AvailableExpression, uint32_t> ExprToId;
  std::vector<AvailableExpression> SortedExprs;
  llvm::DenseMap<llvm::Value *, llvm::SmallVector<uint32_t, 4>> ValueToExprs;
  llvm::DenseMap<llvm::Instruction *, llvm::SmallVector<AvailableExpression, 1>>
      RawComputed;

  auto *M = Entry->getParent();
  llvm::SmallVector<AvailableExpression, 2> TempExprs;
  if (M != nullptr) {
    for (auto &F : *M) {
      for (auto &BB : F) {
        for (auto &I : BB) {
          collectComputedExpressions(&I, TempExprs);
          if (!TempExprs.empty()) {
            auto &Dst = RawComputed[&I];
            for (const auto &Expr : TempExprs) {
              ExprToId.emplace(Expr, 0u);
              Dst.push_back(Expr);
            }
          }
        }
      }
    }
  }

  SortedExprs.reserve(ExprToId.size());
  for (auto &KV : ExprToId) {
    KV.second = static_cast<uint32_t>(SortedExprs.size());
    SortedExprs.push_back(KV.first);
    const uint32_t Id = KV.second;
    for (llvm::Value *Op : KV.first.Operands) {
      auto &List = ValueToExprs[Op];
      if (List.empty() || List.back() != Id) {
        List.push_back(Id);
      }
    }
  }

  llvm::DenseMap<llvm::Instruction *, InterAvailEffects> Effects;
  for (const auto &EntryComputed : RawComputed) {
    auto &Eff = Effects[EntryComputed.first];
    for (const auto &Expr : EntryComputed.second) {
      Eff.GenExprs.push_back(ExprToId.find(Expr)->second);
    }
  }
  if (M != nullptr) {
    for (auto &F : *M) {
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (I.getType()->isVoidTy()) {
            continue;
          }
          auto It = ValueToExprs.find(&I);
          if (It != ValueToExprs.end()) {
            Effects[&I].KillExprs = It->second;
          }
        }
      }
    }
  }

  const unsigned NumExprs = static_cast<unsigned>(SortedExprs.size());
  FastInterAvailableExpressionsProblem Problem(Entry, NumExprs,
                                               std::move(Effects));
  InterMonoSolver<detail::IndexedBitSetAnalysisTypes,
                  kDefaultAvailableExpressionsCallStringLength>
      Solver(Problem);
  Solver.solve();

  const llvm::BitVector AllExprsBV(NumExprs, true);
  return detail::materializeInterResult<InterMonoAvailableExpressionsResult>(
      Solver.getResults(),
      [&SortedExprs](const llvm::BitVector &BV,
                     AvailableExpressionsDomain::value_type &Dest) {
        detail::bitVectorToStdSetHint(BV, SortedExprs, Dest);
      },
      &AllExprsBV);
}

} // namespace mono
