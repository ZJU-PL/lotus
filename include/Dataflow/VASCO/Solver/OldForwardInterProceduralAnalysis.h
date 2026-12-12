#pragma once

#include "Dataflow/VASCO/Core/InterProceduralAnalysis.h"

#include <algorithm>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vasco {

template <typename M, typename N, typename A>
class OldForwardInterProceduralAnalysis
    : public InterProceduralAnalysis<M, N, A> {
public:
  using Base = InterProceduralAnalysis<M, N, A>;
  using typename Base::CallSiteType;
  using typename Base::ContextPtr;
  using typename Base::ContextType;

  OldForwardInterProceduralAnalysis() : Base(false) {}

  void doAnalysis() override {
    this->ParallelExecutionActive = false;

    for (const auto &EntryPoint :
         this->programRepresentation().getEntryPoints()) {
      auto Layout = this->getOrBuildGraphLayoutUnlocked(EntryPoint);
      auto EntryContext =
          std::make_shared<vasco::Context<M, N, A>>(EntryPoint, Layout);
      initContext(EntryContext, this->boundaryValue(EntryPoint));
    }

    while (!AnalysisStack.empty()) {
      auto CurrentContext = AnalysisStack.back();
      auto &LocalWorkList = CurrentContext->getWorkList();

      if (!LocalWorkList.empty()) {
        const auto &Layout = CurrentContext->getGraphLayout();
        if (Layout && !LocalWorkList.hasExtraNodes()) {
          const std::size_t PoppedId = LocalWorkList.popMinIndexed();
          if (PoppedId < Layout->size()) {
            const N &Node = Layout->nodeOf(PoppedId);
            const bool IsCall = this->programRepresentation().isCall(Node);
            const bool WasEvaluated = CurrentContext->isNodeEvaluated(PoppedId);

            const auto Predecessors = Layout->predsOf(PoppedId);
            if (Predecessors.size() == 1) {
              const A &PredOut =
                  CurrentContext->getValueAfterById(Predecessors[0]);
              if (WasEvaluated && !IsCall &&
                  PredOut == CurrentContext->getValueBeforeById(PoppedId)) {
                continue;
              }
              CurrentContext->setValueBeforeById(PoppedId, PredOut);
            } else if (Predecessors.size() > 1) {
              A In = CurrentContext->getValueAfterById(Predecessors[0]);
              for (std::size_t I = 1; I < Predecessors.size(); ++I) {
                In = this->meet(
                    In, CurrentContext->getValueAfterById(Predecessors[I]));
              }
              if (WasEvaluated && !IsCall &&
                  In == CurrentContext->getValueBeforeById(PoppedId)) {
                continue;
              }
              CurrentContext->setValueBeforeById(PoppedId, std::move(In));
            }

            const A &PrevOut = CurrentContext->getValueAfterById(PoppedId);
            const A &In = CurrentContext->getValueBeforeById(PoppedId);
            CurrentContext->markNodeEvaluated(PoppedId);

            auto MaybeOut = flowFunction(CurrentContext, Node, In);
            bool OutChanged = false;
            if (MaybeOut.has_value() && !(*MaybeOut == PrevOut)) {
              CurrentContext->setValueAfterById(PoppedId, std::move(*MaybeOut));
              OutChanged = true;
            }

            if (OutChanged) {
              for (const std::size_t SuccId : Layout->succsOf(PoppedId)) {
                LocalWorkList.insertId(SuccId);
              }
            }
            if (Layout->isTail(PoppedId) &&
                (OutChanged || !CurrentContext->isAnalysed())) {
              LocalWorkList.insertSentinel();
            }
          } else {
            finalizeContext(CurrentContext, Layout);
          }
        } else {
          processSlowStep(CurrentContext);
        }
      } else {
        AnalysisStack.pop_back();
        OnAnalysisStack.erase(CurrentContext.get());
      }
    }

    this->sanityCheckAnalysedContexts();
  }

protected:
  void initContext(ContextPtr Context, const A &EntryValue) {
    const auto &Layout = Context->getGraphLayout();
    const A Top = this->topValue();
    Context->initializeValues(Top);

    Context->setEntryValue(this->copy(EntryValue));
    if (Layout) {
      auto &LocalWorkList = Context->getWorkList();
      for (const std::size_t HeadId : Layout->heads()) {
        Context->setValueBeforeById(HeadId, this->copy(EntryValue));
        LocalWorkList.insertId(HeadId);
      }
    } else if (const auto Graph = Context->getControlFlowGraph()) {
      for (const auto &Node : Graph->nodes()) {
        Context->setValueBefore(Node, Top);
        Context->setValueAfter(Node, Top);
      }
      for (const auto &Head : Graph->heads()) {
        Context->setValueBefore(Head, this->copy(EntryValue));
        Context->getWorkList().insert(Head);
      }
    }

    this->registerContextUnlocked(Context);
    pushToStack(std::move(Context));
  }

  std::optional<A> processCall(ContextPtr CallerContext, const N &CallNode,
                               const M &Method, const A &EntryValue) {
    CallSiteType CallSite(CallerContext, CallNode);

    auto CalleeContext = this->getContextUnlocked(Method, EntryValue);
    if (!CalleeContext) {
      auto Layout = this->getOrBuildGraphLayoutUnlocked(Method);
      CalleeContext = std::make_shared<vasco::Context<M, N, A>>(Method, Layout);
      initContext(CalleeContext, EntryValue);
    } else {
      this->recordContextReuse();
    }

    this->ContextTransitions.addTransition(CallSite, CalleeContext);

    if (CalleeContext->isAnalysed()) {
      return CalleeContext->getExitValue();
    }
    return std::nullopt;
  }

  virtual std::optional<A> flowFunction(ContextPtr Context, const N &Node,
                                        const A &InValue) = 0;

private:
  void finalizeContext(const ContextPtr &CurrentContext,
                       const typename Base::LayoutPtr &Layout) {
    const bool WasAnalysed = CurrentContext->isAnalysed();
    const auto &Tails = Layout->tails();
    bool ExitChanged = false;

    if (Tails.size() == 1) {
      const A &ExitFlow = CurrentContext->getValueAfterById(Tails[0]);
      ExitChanged = !(ExitFlow == CurrentContext->getExitValue());
      if (ExitChanged) {
        CurrentContext->setExitValue(ExitFlow);
      }
    } else {
      A ExitFlow = Tails.empty() ? this->topValue()
                                 : CurrentContext->getValueAfterById(Tails[0]);
      for (std::size_t I = 1; I < Tails.size(); ++I) {
        ExitFlow =
            this->meet(ExitFlow, CurrentContext->getValueAfterById(Tails[I]));
      }
      ExitChanged = !(ExitFlow == CurrentContext->getExitValue());
      if (ExitChanged) {
        CurrentContext->setExitValue(std::move(ExitFlow));
      }
    }

    CurrentContext->markAnalysed();

    if (!WasAnalysed || ExitChanged) {
      const auto *Callers = this->ContextTransitions.getCallers(CurrentContext);
      if (Callers) {
        for (const auto &CallSite : *Callers) {
          auto CallingContext = CallSite.getCallingContext();
          CallingContext->getWorkList().insert(CallSite.getCallNode());
          pushToStack(std::move(CallingContext));
        }
      }
    }

    if (this->getFreeResultsOnTheFly()) {
      const auto ReachableContexts =
          this->ContextTransitions.reachableSet(CurrentContext, true);
      bool CanFree = true;
      for (const auto &ReachableContext : ReachableContexts) {
        if (stackContains(ReachableContext)) {
          CanFree = false;
          break;
        }
      }
      if (CanFree) {
        for (const auto &ReachableContext : ReachableContexts) {
          ReachableContext->freeMemory();
        }
      }
    }
  }

  void processSlowStep(const ContextPtr &CurrentContext) {
    auto &LocalWorkList = CurrentContext->getWorkList();
    auto ItemIt = LocalWorkList.begin();
    const auto Item = *ItemIt;
    LocalWorkList.erase(ItemIt);

    if (Item.has_value()) {
      const auto &Node = *Item;
      const auto Graph = CurrentContext->getControlFlowGraph();

      const auto Predecessors = Graph->predsOf(Node);
      if (Predecessors.size() == 1) {
        CurrentContext->setValueBefore(
            Node, CurrentContext->getValueAfter(Predecessors[0]));
      } else if (Predecessors.size() > 1) {
        A In = CurrentContext->getValueAfter(Predecessors[0]);
        for (std::size_t I = 1; I < Predecessors.size(); ++I) {
          In = this->meet(In, CurrentContext->getValueAfter(Predecessors[I]));
        }
        CurrentContext->setValueBefore(Node, In);
      }

      const A &PrevOut = CurrentContext->getValueAfter(Node);
      const A &In = CurrentContext->getValueBefore(Node);

      auto MaybeOut = flowFunction(CurrentContext, Node, In);
      bool OutChanged = false;
      if (MaybeOut.has_value() && !(*MaybeOut == PrevOut)) {
        CurrentContext->setValueAfter(Node, *MaybeOut);
        OutChanged = true;
      }

      if (OutChanged) {
        for (const auto &Successor : Graph->succsOf(Node)) {
          LocalWorkList.insert(Successor);
        }
      }
      if (OutChanged || !CurrentContext->isAnalysed()) {
        for (const auto &Tail : Graph->tails()) {
          if (Tail == Node) {
            LocalWorkList.insert(std::nullopt);
            break;
          }
        }
      }
      return;
    }

    const auto Graph = CurrentContext->getControlFlowGraph();
    const auto Tails = Graph->tails();
    A ExitFlow = Tails.empty() ? this->topValue()
                               : CurrentContext->getValueAfter(Tails[0]);
    for (std::size_t I = 1; I < Tails.size(); ++I) {
      ExitFlow = this->meet(ExitFlow, CurrentContext->getValueAfter(Tails[I]));
    }
    const bool WasAnalysed = CurrentContext->isAnalysed();
    const bool ExitChanged = !(ExitFlow == CurrentContext->getExitValue());
    if (ExitChanged) {
      CurrentContext->setExitValue(std::move(ExitFlow));
    }
    CurrentContext->markAnalysed();

    if (!WasAnalysed || ExitChanged) {
      const auto *Callers = this->ContextTransitions.getCallers(CurrentContext);
      if (Callers) {
        for (const auto &CallSite : *Callers) {
          auto CallingContext = CallSite.getCallingContext();
          CallingContext->getWorkList().insert(CallSite.getCallNode());
          pushToStack(std::move(CallingContext));
        }
      }
    }
  }

  void pushToStack(ContextPtr Context) {
    if (OnAnalysisStack.insert(Context.get()).second) {
      AnalysisStack.push_back(std::move(Context));
    }
  }

  bool stackContains(const ContextPtr &Context) const noexcept {
    return OnAnalysisStack.count(Context.get()) != 0;
  }

  std::vector<ContextPtr> AnalysisStack;
  std::unordered_set<const ContextType *> OnAnalysisStack;
};

} // namespace vasco
