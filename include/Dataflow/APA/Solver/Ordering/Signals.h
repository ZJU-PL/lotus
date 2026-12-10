#pragma once

#include "Dataflow/APA/Core/PathExpr.h"
#include "Dataflow/APA/Solver/Ordering/Policy.h"

#include <map>
#include <vector>

namespace elimination::order {

// HybridNoStar charges duplicated left prefixes at splits and repeated right
// tails at joins. Keep the chain tie-break below a structural cost unit.
template <typename TransferT, typename AdjacencyT>
OrderSignals collectPrefixSignals(
    const AdjacencyT &Pred, const AdjacencyT &Succ,
    const typename PathExprFactory<TransferT>::Ref &Base,
    const typename PathExprFactory<TransferT>::Ref &Self,
    const PathExprFactory<TransferT> &Factory,
    const OrderPolicyOptions &Options) {
  using Exprs = PathExprFactory<TransferT>;
  OrderSignals Signals;
  const auto OffSucc = Succ.size();
  if (Pred.size() == 0 || OffSucc == 0)
    return Signals;

  const bool HasBase = Base && !Exprs::isZero(Base);
  const auto EffectivePreds = Pred.size() + static_cast<std::size_t>(HasBase);
  const bool HasLoop = Self && !Exprs::isZero(Self) && !Exprs::isOne(Self);
  auto Size = [&](const typename Exprs::Ref &Root) {
    const auto Count =
        Factory.cachedReachableNodeCount(Root, Options.DAGSizeCap);
    if (!Count)
      throw std::logic_error(
          "APA scoring requires construction-cached DAG sizes");
    return static_cast<double>(*Count);
  };

  Signals.structural =
      static_cast<double>(EffectivePreds) * static_cast<double>(OffSucc);
  if (EffectivePreds == 1 && OffSucc == 1 && !HasLoop) {
    const double Span = 2.0 * Size(Pred[0].second) + 0.5 * Size(Succ[0].second);
    const double ExprPerStructuralUnit =
        Options.StructuralCap > 0.0
            ? Options.ExpressionCap / Options.StructuralCap
            : 64.0;
    const double Budget = std::max(1.0, 0.45 * ExprPerStructuralUnit - 1.0);
    Signals.expression = 1.0 + Budget * (Span / (Span + 32.0));
    return Signals;
  }

  double PredSum = 0.0;
  if (OffSucc > 1) {
    if (HasBase)
      PredSum = Size(Base);
    for (const auto &P : Pred)
      PredSum += Size(P.second);
  }
  double SuccSum = 0.0;
  if (EffectivePreds > 1) {
    for (const auto &S : Succ) {
      const auto Kind = S.second->K;
      const bool Composite = Kind == Exprs::Kind::Concat ||
                             Kind == Exprs::Kind::Union ||
                             Kind == Exprs::Kind::Star;
      SuccSum += (Composite ? 2.0 : 1.0) * Size(S.second);
    }
  }
  const double SelfSize = HasLoop ? Size(Self) : 0.0;
  Signals.expression = static_cast<double>(OffSucc - 1) * PredSum +
                       static_cast<double>(EffectivePreds - 1) * SuccSum +
                       Signals.structural * (SelfSize + 1.0);
  return Signals;
}

// Read-only local graph view. Metadata must have been cached at construction;
// scoring never traverses expressions or executes speculative elimination.
template <typename TransferT, typename EdgeExistsT, typename AdjacencyT>
OrderSignals collectSignals(
    std::size_t Node, const AdjacencyT &Pred, const AdjacencyT &Succ,
    const typename PathExprFactory<TransferT>::Ref &Self,
    const PathExprFactory<TransferT> &Factory,
    const OrderPolicyOptions &Options, PolicyRequirements Needs,
    EdgeExistsT EdgeExists, bool DiagonalInAdjacency = true) {
  using Exprs = PathExprFactory<TransferT>;
  const auto HasSelf = DiagonalInAdjacency
                           ? static_cast<std::size_t>(static_cast<bool>(Self))
                           : std::size_t{0};
  const std::size_t OffPred = Pred.size() - HasSelf;
  const std::size_t OffSucc = Succ.size() - HasSelf;
  OrderSignals Signals;
  Signals.structural =
      static_cast<double>(OffPred) * static_cast<double>(OffSucc);
  auto Size = [&](const typename Exprs::Ref &Root) {
    const auto Count =
        Factory.cachedReachableNodeCount(Root, Options.DAGSizeCap);
    if (!Count)
      throw std::logic_error(
          "APA scoring requires construction-cached DAG sizes");
    return *Count;
  };
  const bool Nontrivial = Self && !Exprs::isZero(Self) && !Exprs::isOne(Self);
  const auto SelfSize =
      Nontrivial && (Needs.expression_growth || Needs.star_exposure)
          ? Size(Self)
          : 0;
  if ((Needs.expression_growth || Needs.new_fill) && OffPred > 0 &&
      OffSucc > 0) {
    if (!DiagonalInAdjacency && !Needs.new_fill) {
      double InlineSuccSizes[16];
      std::vector<double> HeapSuccSizes;
      double *SuccSizes = InlineSuccSizes;
      if (OffSucc > 16) {
        HeapSuccSizes.resize(OffSucc);
        SuccSizes = HeapSuccSizes.data();
      }
      std::size_t SIdx = 0;
      for (const auto &S : Succ) {
        SuccSizes[SIdx++] = static_cast<double>(Size(S.second));
      }
      const double SelfDouble = static_cast<double>(SelfSize);
      for (const auto &P : Pred) {
        const double PBase = static_cast<double>(Size(P.second)) + SelfDouble;
        for (std::size_t J = 0; J < OffSucc; ++J) {
          Signals.expression += (PBase + SuccSizes[J]) + 2.0;
        }
      }
    } else {
      for (const auto &P : Pred) {
        if (DiagonalInAdjacency && P.first == Node)
          continue;
        for (const auto &S : Succ) {
          if (DiagonalInAdjacency && S.first == Node)
            continue;
          if (Needs.expression_growth) {
            Signals.expression += static_cast<double>(Size(P.second)) +
                                  static_cast<double>(SelfSize) +
                                  static_cast<double>(Size(S.second)) + 2.0;
          }
          if (Needs.new_fill && P.first != S.first &&
              !EdgeExists(P.first, S.first)) {
            Signals.fill += 1.0;
          }
        }
      }
    }
  }
  if (Needs.star_exposure && Nontrivial &&
      (!Options.IsStarResultCached ||
       !Options.IsStarResultCached(Self.get()))) {
    Signals.star = static_cast<double>(SelfSize);
  }
  return Signals;
}

} // namespace elimination::order
