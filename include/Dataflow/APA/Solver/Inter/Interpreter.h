#pragma once

#include "Dataflow/APA/Solver/Inter/Transfer.h"

namespace elimination {

template <typename AnalysisTypesT, unsigned K,
          typename AtomT = InterSummaryTransferAtom<AnalysisTypesT>>
class InterSummaryTransferEvaluator final {
public:
  using ProblemTy = InterEliminationProblem<AnalysisTypesT>;
  using fact_t = typename AnalysisTypesT::fact_t;
  using n_t = typename AnalysisTypesT::n_t;
  using f_t = typename AnalysisTypesT::f_t;
  using transfer_t = typename AnalysisTypesT::transfer_t;
  using i_t = typename AnalysisTypesT::i_t;
  using result_t = InterDataFlowResultT<K, fact_t, transfer_t, n_t>;
  using Context = mono::CallStringCTX<n_t, K>;
  using atom_t = AtomT;
  using expr_factory_t = PathExprFactory<atom_t>;
  using expr_ref_t = typename expr_factory_t::Ref;

  struct FastLookup {
    const void *Host = nullptr;
    const std::vector<f_t> &(*GetCallees)(const void *, n_t) = nullptr;
    const std::vector<n_t> &(*GetReturnSites)(const void *, n_t) = nullptr;
    void (*ForEachCalleeExit)(
        const void *, f_t, const Context &,
        void (*Visitor)(void *, n_t, const fact_t &),
        void *VisitorCtx) = nullptr;
  };

  InterSummaryTransferEvaluator(ProblemTy &Problem, const i_t &ICF,
                                const result_t &Result, const Context &Ctx,
                                const FastLookup *Lookup = nullptr,
                                unsigned ContextK = K)
      : Problem(Problem), ICF(ICF), Result(Result), Ctx(Ctx), Lookup(Lookup),
        ContextK(ContextK) {}

  fact_t apply(const atom_t &Atom, const fact_t &In) const {
    switch (Atom.K) {
    case atom_t::Kind::RawNormal:
      return applyRawNormal(Atom.NormalTransfer, In);
    case atom_t::Kind::Normal:
      return applyNormalEdge(Atom.NormalTransfer, In);
    case atom_t::Kind::CallEntry:
      return applyCallEntry(Atom.CallSite, Atom.Callee, In);
    case atom_t::Kind::ReturnExit:
      return applyReturnExit(Atom.CallSite, Atom.Callee, Atom.ExitStmt,
                             Atom.RetSite, In);
    case atom_t::Kind::CallToRet:
      return applyCallToRet(Atom.CallSite, Atom.RetSite, Atom.Callees, In);
    }
    return Problem.bottom();
  }

  fact_t applyRawNormal(const transfer_t &T, const fact_t &In) const {
    return Problem.applyTransfer(T, In);
  }

  fact_t applyNormalEdge(const transfer_t &T, const fact_t &In) const {
    fact_t Out = Problem.applyTransfer(T, In);
    const auto Anchor = Problem.transferNode(T);
    if (!ICF.isCallSite(Anchor)) {
      return Out;
    }

    if (Problem.direction() != dataflow::controlflow::FlowDirection::Forward) {
      return Out;
    }

    const auto RetSite = Problem.transferSuccessor(T);
    return applyForwardCallEffects(Anchor, RetSite, In, Out);
  }

  fact_t applyCallEntry(n_t CallSite, f_t Callee, const fact_t &In) const {
    return Problem.callFlow(CallSite, Callee, In);
  }

  fact_t applyReturnExit(n_t CallSite, f_t Callee, n_t ExitStmt, n_t RetSite,
                         const fact_t &In) const {
    return Problem.returnFlow(CallSite, Callee, ExitStmt, RetSite, In);
  }

  fact_t applyReturnExitWithCallerFact(n_t CallSite, f_t Callee, n_t ExitStmt,
                                       n_t RetSite, const fact_t &CalleeExit,
                                       const fact_t &CallerFact) const {
    return Problem.returnFlowWithCallerFact(CallSite, Callee, ExitStmt, RetSite,
                                            CalleeExit, CallerFact);
  }

  fact_t applyCallToRet(n_t CallSite, n_t RetSite,
                        const std::vector<f_t> &Callees,
                        const fact_t &In) const {
    return Problem.callToRetFlow(CallSite, RetSite, Callees, In);
  }

  fact_t applyForwardCallEffects(n_t CallSite, n_t RetSite,
                                 const fact_t &BeforeCall,
                                 const fact_t &AfterNormal) const {
    fact_t Out = AfterNormal;
    if (Lookup != nullptr) {
      const auto &Callees = Lookup->GetCallees(Lookup->Host, CallSite);
      if (RetSite != n_t{}) {
        Out = applyCallToRet(CallSite, RetSite, Callees, Out);
      } else {
        const auto &RetSites = Lookup->GetReturnSites(Lookup->Host, CallSite);
        if (!RetSites.empty()) {
          Out = applyCallToRet(
              CallSite, RetSites.size() == 1 ? RetSites.front() : n_t{},
              Callees, Out);
        }
      }
      if (Callees.empty()) {
        return Out;
      }
      const auto &RetSites = Lookup->GetReturnSites(Lookup->Host, CallSite);
      Context CalleeCtx = Ctx;
      CalleeCtx.push_back_capped(CallSite, ContextK);
      struct ReturnVisitorCtx {
        const InterSummaryTransferEvaluator *Self;
        const std::vector<n_t> *RetSites;
        n_t CallSite;
        f_t Callee;
        n_t RetSite;
        const fact_t *BeforeCall;
        fact_t *Out;
      } VCtx{this, &RetSites, CallSite, f_t{}, RetSite, &BeforeCall, &Out};
      for (auto Callee : Callees) {
        VCtx.Callee = Callee;
        Lookup->ForEachCalleeExit(
            Lookup->Host, Callee, CalleeCtx,
            [](void *Raw, n_t Exit, const fact_t &ExitFacts) {
              if (Exit == n_t{})
                return;
              auto *C = static_cast<ReturnVisitorCtx *>(Raw);
              for (auto CandidateRetSite : *C->RetSites) {
                if (CandidateRetSite == n_t{})
                  continue;
                if (C->RetSite != n_t{} && CandidateRetSite != C->RetSite)
                  continue;
                auto Returned = C->Self->applyReturnExitWithCallerFact(
                    C->CallSite, C->Callee, Exit, CandidateRetSite, ExitFacts,
                    *C->BeforeCall);
                *C->Out = C->Self->Problem.join(*C->Out, Returned);
              }
            },
            &VCtx);
      }
      return Out;
    }

    const auto Callees = ICF.getCalleesOfCallAt(CallSite);
    if (RetSite != n_t{}) {
      Out = applyCallToRet(CallSite, RetSite, Callees, Out);
    } else {
      const auto RetSites = ICF.getReturnSitesOfCallAt(CallSite);
      if (!RetSites.empty()) {
        Out = applyCallToRet(
            CallSite, RetSites.size() == 1 ? RetSites.front() : n_t{}, Callees,
            Out);
      }
    }

    if (Callees.empty()) {
      return Out;
    }

    Context CalleeCtx = Ctx;
    CalleeCtx.push_back_capped(CallSite, ContextK);
    for (auto Callee : Callees) {
      auto Starts = ICF.getStartPointsOf(Callee);
      auto Exits = ICF.getExitPointsOf(Callee);
      if (Starts.empty() || Exits.empty()) {
        continue;
      }
      for (auto Exit : Exits) {
        if (Exit == n_t{}) {
          continue;
        }
        auto *ExitFacts = Result.tryOUT(Exit, CalleeCtx);
        if (ExitFacts == nullptr) {
          continue;
        }
        for (auto CandidateRetSite : ICF.getReturnSitesOfCallAt(CallSite)) {
          if (CandidateRetSite == n_t{}) {
            continue;
          }
          if (RetSite != n_t{} && CandidateRetSite != RetSite) {
            continue;
          }
          auto Returned = applyReturnExitWithCallerFact(
              CallSite, Callee, Exit, CandidateRetSite, *ExitFacts, BeforeCall);
          Out = Problem.join(Out, Returned);
        }
      }
    }
    return Out;
  }

  fact_t evaluateExpr(const expr_ref_t &Expr, const fact_t &In,
                      std::size_t MaxStarIterations = 100000) const {
    if (!Expr) {
      return Problem.bottom();
    }

    switch (Expr->K) {
    case expr_factory_t::Kind::Zero:
      return Problem.bottom();
    case expr_factory_t::Kind::One:
      return In;
    case expr_factory_t::Kind::Atom:
      return apply(*Expr->Transfer, In);
    case expr_factory_t::Kind::Union: {
      auto L = evaluateExpr(Expr->L, In, MaxStarIterations);
      auto R = evaluateExpr(Expr->R, In, MaxStarIterations);
      return Problem.join(L, R);
    }
    case expr_factory_t::Kind::Concat: {
      auto Mid = evaluateExpr(Expr->L, In, MaxStarIterations);
      return evaluateExpr(Expr->R, Mid, MaxStarIterations);
    }
    case expr_factory_t::Kind::Star: {
      detail::ScopedNestedNanoseconds Timer(SemanticStarTimeNs, StarDepth);
      auto Cur = In;
      for (std::size_t I = 0; I < MaxStarIterations; ++I) {
        ++StarIterations;
        auto Next =
            Problem.join(In, evaluateExpr(Expr->L, Cur, MaxStarIterations));
        if (Problem.equal(Next, Cur)) {
          return Cur;
        }
        Cur = std::move(Next);
      }
      return Cur;
    }
    }
    return Problem.bottom();
  }

  std::uint64_t semanticStarTimeNs() const { return SemanticStarTimeNs; }
  std::size_t starIterations() const { return StarIterations; }

private:
  ProblemTy &Problem;
  const i_t &ICF;
  const result_t &Result;
  Context Ctx;
  const FastLookup *Lookup = nullptr;
  unsigned ContextK = K;
  mutable std::uint64_t SemanticStarTimeNs = 0;
  mutable std::size_t StarIterations = 0;
  mutable std::size_t StarDepth = 0;
};


} // namespace elimination
