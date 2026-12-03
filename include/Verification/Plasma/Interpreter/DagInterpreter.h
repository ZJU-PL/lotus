//===-- Verification/Plasma/Interpreter/DagInterpreter.h --------------------===//
//
// DAG interpreter.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"

#include "Verification/Plasma/Caches/TopsortCache.h"
#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Fluid/IFluid.h"
#include "Verification/Plasma/Interpreter/IEnterCallRegistrar.h"
#include "Verification/Plasma/Interpreter/NoOpEnterCallRegistrar.h"
#include "Verification/Plasma/RegexDag/IDagOverlay.h"
#include "Verification/Plasma/Statistics/PlasmaStats.h"
#include "Verification/Plasma/Storage/MapBasedStorage.h"
#include "Verification/Plasma/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Summarizers/ILoopSummarizer.h"
#include "Verification/Plasma/Worklist/PriorityWorklist.h"

#include <functional>
#include <stdexcept>
#include <type_traits>

namespace lotus {
namespace plasma {

template <typename L, typename StateT> class DagInterpreter final {
public:
  using Label = L;
  using State = StateT;
  using Dag = RegexDag<L>;
  using Node = RegexDagNode<L>;
  using Domain = AbstractDomain<L, State>;

  DagInterpreter(PlasmaStats &stats, const Domain &domain,
                 const IFluid<State> &fluid)
      : stats_(stats), domain_(domain), fluid_(fluid) {}

  void setLoopSummarizer(ILoopSummarizer<L, State> &loopSummarizer) {
    loopSummarizer_ = &loopSummarizer;
  }

  void setCallSummarizer(ICallSummarizer<State> *callSummarizer) {
    callSummarizer_ = callSummarizer;
  }

  void setEnterCallRegistrar(IEnterCallRegistrar<State> *enterCallRegistrar) {
    enterCallRegistrar_ = enterCallRegistrar;
  }

  /// Optional: set a timer that returns false when processing should stop
  /// (timeout). When set, checked each worklist iteration; interpretation stops
  /// and returns current state (over-approximation) if the timer returns false.
  void setTimer(std::function<bool()> continueProcessing) {
    timer_ = std::move(continueProcessing);
  }

  /// Interpret the DAG using only edges from the overlay and return the value
  /// at the only marker literal within that overlay (or bottom if unreachable).
  State interpretForSingleMarker(const Dag &dag, const IDagOverlay<L> &overlay,
                                 const State &initialInput) {
    MapBasedStorage<const llvm::BasicBlock *, State> storage;

    const auto &order = topsortCache_.topsort(dag);
    PriorityWorklist<Node *, State> worklist(
        order,
        [&](const State &a, const State &b) { return domain_.join(a, b); });

    for (Node *src : overlay.sources(dag)) {
      worklist.add(src, initialInput);
    }

    while (worklist.advance()) {
      if (timer_ && !timer_()) {
        break; // Timeout: return current over-approximation
      }
      Node *cur = worklist.getWork();
      State curIn = worklist.getInput();
      if (fluid_.shallBeAbstracted(curIn)) {
        curIn = domain_.alpha(curIn);
      }
      const State curOut = interpretNode(*cur, curIn, storage);

      if (earlyExitAfterStep(overlay, cur, curOut)) {
        continue;
      }
      propagateSuccessors(overlay, cur, curOut, worklist);
    }

    return storage.getSingletonOrDefault(domain_.bottom());
  }

  /// Full interpretation: fill \p storage for all overlay sinks and call
  /// \p enterCallRegistrar when hitting EnterCall transitions. Used by
  /// IcfgInterpreter.
  void
  interpretWithCalls(const Dag &dag, const IDagOverlay<L> &overlay,
                     const State &initialInput,
                     MapBasedStorage<const llvm::BasicBlock *, State> &storage,
                     IEnterCallRegistrar<State> &enterCallRegistrar) {
    const auto &order = topsortCache_.topsort(dag);
    PriorityWorklist<Node *, State> worklist(
        order,
        [&](const State &a, const State &b) { return domain_.join(a, b); });

    for (Node *src : overlay.sources(dag)) {
      worklist.add(src, initialInput);
    }

    while (worklist.advance()) {
      if (timer_ && !timer_()) {
        break; // Timeout
      }
      Node *cur = worklist.getWork();
      State curIn = worklist.getInput();
      if (fluid_.shallBeAbstracted(curIn)) {
        curIn = domain_.alpha(curIn);
      }
      const State curOut =
          interpretNodeWithCalls(*cur, curIn, storage, enterCallRegistrar);

      if (earlyExitAfterStep(overlay, cur, curOut)) {
        continue;
      }
      propagateSuccessors(overlay, cur, curOut, worklist);
    }
  }

private:
  template <typename X = L>
  typename std::enable_if<std::is_same<X, Transition>::value, void>::type
  propagateSuccessors(const IDagOverlay<L> &overlay, Node *cur,
                      const State &curOut,
                      PriorityWorklist<Node *, State> &worklist) {
    const auto succs = overlay.successorsOf(cur);
    if (succs.size() <= 1 || !domain_.supportsSplitBlockTransfer()) {
      for (Node *succ : succs) {
        worklist.add(succ, curOut);
      }
      return;
    }

    // Group single-predecessor literal Edge successors sharing (srcBB,
    // segmentStart) so multi-way branches/switches execute the block body
    // segment `[segmentStart, term)` once instead of once per outgoing edge.
    struct SplitCandidate {
      Node *node = nullptr;
      const Transition *trans = nullptr;
    };
    llvm::SmallVector<SplitCandidate, 8> candidates;
    const llvm::BasicBlock *commonSrc = nullptr;
    const llvm::Instruction *commonSegStart = nullptr;
    const llvm::Instruction *commonTerm = nullptr;
    bool homogeneous = true;

    for (Node *succ : succs) {
      if (!succ || succ->getIncomingNodes().size() != 1) {
        homogeneous = false;
        break;
      }
      const auto &rx = succ->getContent();
      const auto *lit =
          rx ? dynamic_cast<const lotus::pathexpressions::Literal<L> *>(
                   rx.get())
             : nullptr;
      if (!lit) {
        homogeneous = false;
        break;
      }
      const Transition &t = lit->getLetter();
      if (t.kind != TransitionKind::Edge || !t.source || !t.target ||
          t.stopBefore != nullptr || !t.segmentStart) {
        homogeneous = false;
        break;
      }
      const llvm::Instruction *term = t.source->getTerminator();
      if (!term || t.segmentStart == term) {
        homogeneous = false;
        break;
      }
      if (!commonSrc) {
        commonSrc = t.source;
        commonSegStart = t.segmentStart;
        commonTerm = term;
      } else if (t.source != commonSrc || t.segmentStart != commonSegStart) {
        homogeneous = false;
        break;
      }
      candidates.push_back({succ, &t});
    }

    if (!homogeneous || candidates.size() < 2) {
      for (Node *succ : succs) {
        worklist.add(succ, curOut);
      }
      return;
    }

    State bodyIn = curOut;
    if (fluid_.shallBeAbstracted(bodyIn)) {
      bodyIn = domain_.alpha(bodyIn);
    }
    const Transition bodyT = Transition::makeEdge(
        0, commonSrc, commonSrc, 0, 1, commonSegStart, commonTerm);
    const State bodyOut = domain_.post(bodyT, bodyIn);
    if (domain_.isBottomLiteral(bodyOut) ||
        domain_.isEqBottomResult(bodyOut).isTrueForAbstraction()) {
      return;
    }

    for (const SplitCandidate &cand : candidates) {
      const Transition &orig = *cand.trans;
      const Transition termT = Transition::makeEdge(
          orig.id, orig.source, orig.target, orig.sourceOrdinal,
          orig.targetOrdinal, commonTerm, nullptr);
      const State edgeOut = domain_.post(termT, bodyOut);
      if (earlyExitAfterStep(overlay, cand.node, edgeOut)) {
        continue;
      }
      for (Node *next : overlay.successorsOf(cand.node)) {
        worklist.add(next, edgeOut);
      }
    }
  }

  template <typename X = L>
  typename std::enable_if<!std::is_same<X, Transition>::value, void>::type
  propagateSuccessors(const IDagOverlay<L> &overlay, Node *cur,
                      const State &curOut,
                      PriorityWorklist<Node *, State> &worklist) {
    for (Node *succ : overlay.successorsOf(cur)) {
      worklist.add(succ, curOut);
    }
  }
  bool earlyExitAfterStep(const IDagOverlay<L> &overlay, Node *curNode,
                          const State &curOut) {
    bool earlyExit = domain_.isBottomLiteral(curOut);
    if (!earlyExit && overlay.successorsOf(curNode).size() > 1) {
      stats_.increment(
          PlasmaStats::Key::DAG_INTERPRETER_EARLY_EXIT_QUERIES_NONTRIVIAL);
      earlyExit = domain_.isEqBottomResult(curOut).isTrueForAbstraction();
    }
    if (earlyExit) {
      stats_.increment(PlasmaStats::Key::DAG_INTERPRETER_EARLY_EXITS);
    }
    return earlyExit;
  }

  State
  interpretNode(const Node &node, const State &input,
                MapBasedStorage<const llvm::BasicBlock *, State> &storage) {
    return interpretNodeWithCalls(node, input, storage,
                                  *noOpEnterCallRegistrar());
  }

  State interpretNodeWithCalls(
      const Node &node, const State &input,
      MapBasedStorage<const llvm::BasicBlock *, State> &storage,
      IEnterCallRegistrar<State> &enterCallRegistrar) {
    const auto &regex = node.getContent();
    if (!regex) {
      throw std::logic_error("RegexDagNode has null content");
    }
    if (regex->isEpsilon()) {
      return input;
    }
    if (regex->isEmptySet()) {
      return domain_.bottom();
    }

    if (const auto *lit =
            dynamic_cast<const lotus::pathexpressions::Literal<L> *>(
                regex.get())) {
      return interpretTransitionWithCalls(lit->getLetter(), input, storage,
                                          enterCallRegistrar);
    }
    if (const auto *star =
            dynamic_cast<const lotus::pathexpressions::Star<L> *>(
                regex.get())) {
      stats_.increment(PlasmaStats::Key::LOOP_SUMMARIZER_APPLICATIONS);
      if (!loopSummarizer_) {
        throw std::logic_error("DagInterpreter missing loop summarizer");
      }
      return loopSummarizer_->summarize(*star, node.getSubDag().get(), input);
    }
    throw std::logic_error("Unexpected node content in RegexDag");
  }

  static NoOpEnterCallRegistrar<State> *noOpEnterCallRegistrar() {
    static NoOpEnterCallRegistrar<State> noop;
    return &noop;
  }

  State interpretTransition(
      const L &t, const State &input,
      MapBasedStorage<const llvm::BasicBlock *, State> &storage) {
    return interpretTransitionWithCalls(t, input, storage,
                                        *noOpEnterCallRegistrar());
  }

  State interpretTransitionWithCalls(
      const L &t, const State &input,
      MapBasedStorage<const llvm::BasicBlock *, State> &storage,
      IEnterCallRegistrar<State> &enterCallRegistrar) {
    return interpretTransitionImplWithCalls(t, input, storage,
                                            enterCallRegistrar);
  }

  template <typename X>
  typename std::enable_if<std::is_same<X, Transition>::value, State>::type
  interpretTransitionImplWithCalls(
      const X &t, const State &input,
      MapBasedStorage<const llvm::BasicBlock *, State> &storage,
      IEnterCallRegistrar<State> &enterCallRegistrar) {
    if (t.kind == TransitionKind::Marker) {
      storage.store(t.target, input);
      return input;
    }
    if (t.kind == TransitionKind::EnterCall && t.callee) {
      const State stateAfterCall = domain_.postCall(t, input);
      enterCallRegistrar.registerEnterCall(t.callee->getName().str(),
                                           stateAfterCall);
      return stateAfterCall;
    }
    if (t.kind == TransitionKind::ReturnSummary && t.callee) {
      const State stateAfterCall = domain_.postCall(t, input);
      if (callSummarizer_) {
        const State summary = callSummarizer_->summarizeCall(
            t, t.callee->getName().str(), stateAfterCall);
        return domain_.postReturn(t, input, summary);
      }
      // No summarizer (intraprocedural): optimistically propagate past the
      // call.
      return stateAfterCall;
    }
    return domain_.post(t, input);
  }

  template <typename X>
  typename std::enable_if<!std::is_same<X, Transition>::value, State>::type
  interpretTransitionImplWithCalls(
      const X &t, const State &input,
      MapBasedStorage<const llvm::BasicBlock *, State> &storage,
      IEnterCallRegistrar<State> &enterCallRegistrar) {
    (void)storage;
    (void)enterCallRegistrar;
    return domain_.post(t, input);
  }

  template <typename X>
  typename std::enable_if<std::is_same<X, Transition>::value, State>::type
  interpretTransitionImpl(
      const X &t, const State &input,
      MapBasedStorage<const llvm::BasicBlock *, State> &storage) {
    if (t.kind == TransitionKind::Marker) {
      storage.store(t.target, input);
      return input;
    }
    return domain_.post(t, input);
  }

  template <typename X>
  typename std::enable_if<!std::is_same<X, Transition>::value, State>::type
  interpretTransitionImpl(
      const X &t, const State &input,
      MapBasedStorage<const llvm::BasicBlock *, State> &storage) {
    (void)storage;
    return domain_.post(t, input);
  }

  PlasmaStats &stats_;
  const Domain &domain_;
  const IFluid<State> &fluid_;
  ILoopSummarizer<L, State> *loopSummarizer_ = nullptr;
  ICallSummarizer<State> *callSummarizer_ = nullptr;
  IEnterCallRegistrar<State> *enterCallRegistrar_ = nullptr;
  std::function<bool()> timer_; // Optional: return false to stop (timeout)
  TopsortCache<L> topsortCache_;
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
extern template class lotus::plasma::DagInterpreter<lotus::plasma::Transition,
                                                  bool>;
extern template class lotus::plasma::DagInterpreter<lotus::plasma::Transition,
                                                  lotus::plasma::SymAbsState>;

