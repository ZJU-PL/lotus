#include "Checker/GSAF/Engine/Traversal.h"

#include "EngineDebug.h"
#include "Checker/GSAF/Engine/SummaryInliner.h"
#include "Checker/GSAF/Support/GraphQueries.h"
#include "Utils/Parallel/ThreadPool.h"

#include <algorithm>
#include <utility>

#include <llvm/ADT/ScopeExit.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/raw_ostream.h>

namespace lotus::gsaf {
using namespace llvm;

Traversal::Traversal(FunctionAnalysisContext &Context,
                     SummaryInliner &SummaryInlinerRef)
    : Ctx(Context), Inliner(SummaryInlinerRef) {}

Traversal::~Traversal() {
  ReportSolverStack.clear();
  ReportSolverScopeMarks.clear();
  ReportSolver.reset();
  TryReportSatCache.clear();
  TryReportPinnedExprs.clear();
}

void Traversal::buildRelevantNodes() {
  if (Ctx.RelevantNodesBuilt)
    return;
  Ctx.RelevantNodesBuilt = true;

  Ctx.CommonArgCanInlineInputSmry = !Ctx.isTaintStyle();
  if (auto TaintV = Ctx.asTaintStyle()) {
    for (auto ArgIt = Ctx.Graph->arg_begin(), E = Ctx.Graph->arg_end();
         ArgIt != E; ++ArgIt) {
      if (nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                     GuardedValueFlowNode>(*ArgIt) &&
          !TaintV->isSinkFunction(Ctx.Graph, *ArgIt)) {
        Ctx.CommonArgCanInlineInputSmry = true;
        break;
      }
    }
  }

  const auto &SourceWrapperSmryMap = Inliner.sourceWrapperSummaries();
  const auto &InputSmryMap = Inliner.inputSummaries();
  const auto &OutputSmryMap = Inliner.outputSummaries();

  std::unordered_map<const GuardedValueFlowNode *,
                     std::vector<const GuardedValueFlowNode *>>
      RevParents;
  std::vector<const GuardedValueFlowNode *> CommonArgWorklist;
  std::vector<const GuardedValueFlowNode *> AnyWorklist;

  for (const auto &NodePtr : Ctx.Graph->nodes()) {
    const GuardedValueFlowNode *Node = NodePtr.get();
    if (!Node)
      continue;
    for (const GuardedValueFlowNode *P :
         Node->getValueFlowParents(GSAFOptions::EnableArithmeticFlow)) {
      RevParents[P].push_back(Node);
    }

    bool IsCommonArgRelevant = false;
    bool IsAnyRelevant = false;
    for (const GuardedValueFlowSite *Site : Node->useSites()) {
      if (!Site)
        continue;
      if (isa<GuardedValueFlowReturnSite>(Site)) {
        IsCommonArgRelevant = true;
        IsAnyRelevant = true;
        continue;
      }
      if (auto *CS = dyn_cast<GuardedValueFlowCallSite>(Site)) {
        if (CS->getCalledFunction() != Ctx.F) {
          if (Ctx.isTaintStyle()) {
            auto SrcIt = Ctx.Sources.find(CS);
            if (SrcIt != Ctx.Sources.end() && SrcIt->second.count(Node)) {
              IsCommonArgRelevant = true;
              IsAnyRelevant = true;
            }
            auto SWIt = SourceWrapperSmryMap.find(CS);
            if (SWIt != SourceWrapperSmryMap.end()) {
              auto NodeIt = SWIt->second.find(Node);
              if (NodeIt != SWIt->second.end() && !NodeIt->second.empty()) {
                IsCommonArgRelevant = true;
                IsAnyRelevant = true;
              }
            }
          }
          auto InIt = InputSmryMap.find(std::make_pair(Node, CS));
          if (InIt != InputSmryMap.end() && !InIt->second.empty()) {
            IsAnyRelevant = true;
            if (Ctx.CommonArgCanInlineInputSmry)
              IsCommonArgRelevant = true;
          }
          // Output summaries transfer value flow from actual Node to
          // OutputNode; model them as graph edges rather than terminal relevant
          // sites so dead call-output chains are pruned exactly.
          for (Function *Callee : CS->getCallees()) {
            for (const GuardedValueFlowCallOutputNode *OutputNode :
                 callOutputs(CS, Callee)) {
              auto OutIt =
                  OutputSmryMap.find(std::make_tuple(Node, OutputNode, Callee));
              if (OutIt != OutputSmryMap.end() && !OutIt->second.empty()) {
                RevParents[OutputNode].push_back(Node);
              }
            }
          }
        }
        if (Ctx.Vuln->isPotentialCommonArgSinkCallSite(CS, Node)) {
          IsCommonArgRelevant = true;
          IsAnyRelevant = true;
        }
        if (Ctx.Vuln->isPotentialSinkCallSite(CS, Node))
          IsAnyRelevant = true;
      } else {
        if (Ctx.Vuln->isPotentialCommonArgNonCallSite(Site, Node)) {
          IsCommonArgRelevant = true;
          IsAnyRelevant = true;
        }
        if (Ctx.Vuln->isPotentialNonCallRelevantSite(Site, Node))
          IsAnyRelevant = true;
      }
    }
    if (IsCommonArgRelevant && Ctx.CanReachCommonArgSite.insert(Node).second)
      CommonArgWorklist.push_back(Node);
    if (IsAnyRelevant && Ctx.CanReachAnyRelevantSite.insert(Node).second)
      AnyWorklist.push_back(Node);
  }

  auto propagateBack =
      [&](std::vector<const GuardedValueFlowNode *> &Worklist,
          std::unordered_set<const GuardedValueFlowNode *> &ReachSet) {
        while (!Worklist.empty()) {
          const GuardedValueFlowNode *Cur = Worklist.back();
          Worklist.pop_back();
          auto It = RevParents.find(Cur);
          if (It == RevParents.end())
            continue;
          for (const GuardedValueFlowNode *Pred : It->second) {
            if (ReachSet.insert(Pred).second)
              Worklist.push_back(Pred);
          }
        }
      };

  propagateBack(CommonArgWorklist, Ctx.CanReachCommonArgSite);
  propagateBack(AnyWorklist, Ctx.CanReachAnyRelevantSite);
}

void Traversal::clearSrcGoalTracking() {
  ActiveSrcGoalTracking = false;
  SrcCanReachReturn = false;
  ExpectedDirectSinks.clear();
  ExpectedCallSinks.clear();
  ReportedDirectSinks.clear();
  ReportedCallSinks.clear();
}

bool Traversal::allGoalsReportedForCurrentSrc() const {
  return ActiveSrcGoalTracking && !SrcCanReachReturn &&
         ExpectedDirectSinks.empty() && ExpectedCallSinks.empty();
}

bool Traversal::hasReportedCallSink(const GuardedValueFlowNode *Node,
                                    const GuardedValueFlowCallSite *CS,
                                    InputSummary *Smry) const {
  return ReportedCallSinks.count(std::make_tuple(Node, CS, Smry)) > 0;
}

void Traversal::markDirectSinkReported(const GuardedValueFlowNode *Node,
                                       const GuardedValueFlowSite *Site) {
  if (!ActiveSrcGoalTracking)
    return;
  DirectSinkGoalKey Key{Node, Site};
  ReportedDirectSinks.insert(Key);
  ExpectedDirectSinks.erase(Key);
}

void Traversal::markCallSinkReported(const GuardedValueFlowNode *Node,
                                     const GuardedValueFlowCallSite *CS,
                                     InputSummary *Smry) {
  if (!ActiveSrcGoalTracking)
    return;
  CallSinkGoalKey Key{Node, CS, Smry};
  ReportedCallSinks.insert(Key);
  ExpectedCallSinks.erase(Key);
}

void Traversal::initSrcGoalTracking(const GuardedValueFlowNode *SrcNode,
                                    const GuardedValueFlowSite *SrcSite,
                                    bool IncludeBackwardSearch) {
  clearSrcGoalTracking();
  if (ThreadPool::get()->hasWorkers() || !SrcNode)
    return;

  ActiveSrcGoalTracking = true;
  const bool HasCaller = Ctx.Parent->hasNonBackEdgeCaller(Ctx.F);
  const auto &OutputSmryMap = Inliner.outputSummaries();
  const auto &InputSmryMap = Inliner.inputSummaries();

  std::unordered_set<const GuardedValueFlowNode *> UpVisited;
  std::vector<const GuardedValueFlowNode *> UpWorklist;

  if (IncludeBackwardSearch) {
    std::unordered_set<const GuardedValueFlowNode *> BackVisited;
    std::vector<const GuardedValueFlowNode *> BackWorklist;
    BackVisited.insert(SrcNode);
    BackWorklist.push_back(SrcNode);
    while (!BackWorklist.empty()) {
      const GuardedValueFlowNode *Cur = BackWorklist.back();
      BackWorklist.pop_back();
      if (UpVisited.insert(Cur).second)
        UpWorklist.push_back(Cur);

      if (const auto *CSO = dyn_cast<GuardedValueFlowCallOutputNode>(Cur)) {
        auto *GraphCS = callSite(CSO);
        for (Function *Callee : GraphCS->getCallees()) {
          for (auto InputIt = GraphCS->input_begin(Callee),
                    E = GraphCS->input_end(Callee);
               InputIt != E; ++InputIt) {
            const GuardedValueFlowNode *Actual = (*InputIt).InputNode;
            auto OutIt = OutputSmryMap.find(std::make_tuple(Actual, CSO, Callee));
            if (OutIt == OutputSmryMap.end())
              continue;
            for (OutputSummary *OutSmry : OutIt->second) {
              if (OutSmry->getInlineDepth() >= GSAFOptions::InlineDepth)
                continue;
              auto *OutSrc = OutSmry->getSourceNode();
              if (nodeOfKind<GuardedValueFlowNode::Kind::VariableArgument,
                             GuardedValueFlowNode>(OutSrc)) {
                for (const GuardedValueFlowNode *Arg :
                     GraphCS->getCommonInputs()) {
                  if (Arg && BackVisited.insert(Arg).second)
                    BackWorklist.push_back(Arg);
                }
              } else if (Actual && BackVisited.insert(Actual).second) {
                BackWorklist.push_back(Actual);
              }
            }
          }
        }
      } else {
        for (size_t I = 0; I < Cur->getNumChildren(); ++I) {
          const GuardedValueFlowNode *Child = Cur->getChild(I);
          if (!Child || isa<GuardedValueFlowRegionNode>(Child))
            continue;
          if (const auto *Opcode = dyn_cast<GuardedValueFlowOpcodeNode>(Child)) {
            if (!(Opcode->getOpcodeKind() ==
                  GuardedValueFlowOpcodeNode::OpcodeKind::GetElementPtr) &&
                !(Opcode->getKind() == GuardedValueFlowNode::Kind::CastOpcode) &&
                !(Opcode->getOpcodeKind() ==
                  GuardedValueFlowOpcodeNode::OpcodeKind::Select)) {
              continue;
            }
          }
          if (const auto *Opcode = dyn_cast<GuardedValueFlowOpcodeNode>(Cur)) {
            if (Opcode->getOpcodeKind() ==
                    GuardedValueFlowOpcodeNode::OpcodeKind::Select &&
                Opcode->getOperand(0) == Child) {
              continue;
            }
            if (Opcode->getOpcodeKind() ==
                    GuardedValueFlowOpcodeNode::OpcodeKind::GetElementPtr &&
                Opcode->getOperand(0) != Child) {
              continue;
            }
          }
          if (BackVisited.insert(Child).second)
            BackWorklist.push_back(Child);
        }
      }
    }
  } else {
    UpVisited.insert(SrcNode);
    UpWorklist.push_back(SrcNode);
  }

  Instruction *SrcInst = SrcSite ? SrcSite->getInstruction() : nullptr;
  while (!UpWorklist.empty()) {
    const GuardedValueFlowNode *Cur = UpWorklist.back();
    UpWorklist.pop_back();

    for (const GuardedValueFlowNode *ParentNode :
         Cur->getValueFlowParents(GSAFOptions::EnableArithmeticFlow)) {
      if (ParentNode && UpVisited.insert(ParentNode).second)
        UpWorklist.push_back(ParentNode);
    }

    for (const GuardedValueFlowSite *UseSite : Cur->useSites()) {
      if (!UseSite)
        continue;
      if (isa<GuardedValueFlowReturnSite>(UseSite)) {
        if (HasCaller)
          SrcCanReachReturn = true;
        if (Ctx.Vuln->isPotentialNonCallRelevantSite(UseSite, Cur))
          ExpectedDirectSinks.emplace(Cur, UseSite);
        continue;
      }
      if (const auto *CS = dyn_cast<GuardedValueFlowCallSite>(UseSite)) {
        if (CS->getCalledFunction() != Ctx.F) {
          for (Function *Callee : CS->getCallees()) {
            for (const GuardedValueFlowCallOutputNode *OutputNode :
                 callOutputs(CS, Callee)) {
              auto OutIt =
                  OutputSmryMap.find(std::make_tuple(Cur, OutputNode, Callee));
              if (OutIt != OutputSmryMap.end() && !OutIt->second.empty() &&
                  UpVisited.insert(OutputNode).second) {
                UpWorklist.push_back(OutputNode);
              }
            }
          }
        }
        if (CS == SrcSite)
          continue;
        if (SrcInst && !Ctx.Parent->isReachable(SrcInst, CS->getInstruction()))
          continue;
        if (Ctx.Vuln->isPotentialSinkCallSite(CS, Cur)) {
          ExpectedDirectSinks.emplace(Cur, CS);
        } else {
          auto InIt = InputSmryMap.find(std::make_pair(Cur, CS));
          if (InIt != InputSmryMap.end()) {
            for (InputSummary *CalleeInSmry : InIt->second) {
              if (CalleeInSmry->getInlineDepth() < GSAFOptions::InlineDepth)
                ExpectedCallSinks.emplace(Cur, CS, CalleeInSmry);
            }
          }
        }
      } else {
        if (UseSite == SrcSite)
          continue;
        if (!Ctx.Vuln->isPotentialNonCallRelevantSite(UseSite, Cur))
          continue;
        if (SrcInst &&
            !Ctx.Parent->isReachable(SrcInst, UseSite->getInstruction())) {
          continue;
        }
        ExpectedDirectSinks.emplace(Cur, UseSite);
      }
    }
  }
}

void Traversal::run() {
  DEBUG_WITH_TYPE("smt-solver",
                  dbgs() << "\nFunction Name: " << Ctx.F->getName() << "\n");

  std::vector<Vulnerability::ValueSitePairType> SrcVec;
  Ctx.Vuln->setSources(Ctx.Graph, SrcVec);

  if (Ctx.isTaintStyle()) {
    for (auto &SrcIt : SrcVec) {
      const auto *SrcNode = SrcIt.first;
      const auto *SrcSite = SrcIt.second;
      Ctx.Sources[SrcSite].insert(SrcNode);
    }
  }

  GSAF_DEBUG_GRAPH(Ctx, {
    gvfg::GuardedValueFlowSerializer::writeDot(
        *Ctx.Graph, (Ctx.F->getName().str() + "-gsaf-value-flow.dot").c_str());
  });

  const auto &SourceWrapperSmryMap = Inliner.sourceWrapperSummaries();
  const auto &SourceOutSmryVec = Inliner.sourceOutSummaries();

  const bool HasCaller = Ctx.Parent->hasNonBackEdgeCaller(Ctx.F);
  if (SrcVec.empty() && SourceWrapperSmryMap.empty() &&
      SourceOutSmryVec.empty() && !HasCaller) {
    return;
  }

  buildRelevantNodes();

  GSAF_DEBUG_TRACE(Ctx,
                   dbgs() << "\t [Search from vulnerability-specified sources]\n");
  for (auto &SrcIt : SrcVec) {
    const auto *SrcNode = SrcIt.first;
    const auto *SrcSite = SrcIt.second;

    assert(SrcNode);
    if (Ctx.isTaintStyle())
      assert(SrcSite);

    GSAF_DEBUG_TRACE(
        Ctx,
        dbgs() << "\t [Search from vulnerability-specified sources (node) -> "
               << *SrcNode << "]\n");
    GSAF_DEBUG_TRACE(Ctx, {
      if (SrcSite)
        dbgs() << "\t [Search from vulnerability-specified sources (site) -> "
               << *SrcSite << "]\n";
      else
        dbgs()
            << "\t [Search from vulnerability-specified sources (site) -> null]\n";
    });

    if (Ctx.Vuln->checkNode(SrcNode, Ctx.TraceBuilder)) {
      GSAF_DEBUG_TRACE(Ctx,
                       dbgs() << "\t " << GSAF_SKIP_STR << *SrcNode << "...\n");
      continue;
    }

    Ctx.ensureSolver();
    Ctx.pushState();
    Ctx.TraceBuilder.push();
    Ctx.Solver->push();
    Ctx.Solver->addAll(Ctx.Solver->getDataDeps(SrcNode));
    Ctx.Solver->addAll(Ctx.Solver->getCtrlDeps(SrcNode));

    Ctx.TraceBuilder.add(SrcNode);
    if (SrcSite &&
        SrcNode->getParentBasicBlock() != SrcSite->getParentBasicBlock()) {
      Ctx.Solver->addAll(
          Ctx.Solver->getCtrlDeps(SrcSite->getParentBasicBlock(), Ctx.Graph));
    }

    Ctx.TraceBuilder.add(SrcSite);

    if (Ctx.isTaintStyle()) {
      initSrcGoalTracking(SrcNode, SrcSite, /*IncludeBackwardSearch=*/true);
      runForwardSearch(SrcNode, std::make_pair(SrcNode, SrcSite), 0);
      clearSrcGoalTracking();
    } else if (!isa<GuardedValueFlowReturnNode>(SrcNode)) {
      initSrcGoalTracking(SrcNode, SrcSite, /*IncludeBackwardSearch=*/false);
      Ctx.pushState();
      Ctx.TraceBuilder.push();
      Ctx.Solver->push();
      bottomUpDepthFirstSearch(SrcNode, nullptr,
                               std::make_pair(SrcNode, SrcSite), 0);
      Ctx.Solver->pop();
      Ctx.TraceBuilder.pop();
      Ctx.popState();
      clearSrcGoalTracking();
    }

    Ctx.Solver->pop();
    Ctx.TraceBuilder.pop();
    Ctx.popState();
  }

  GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t [Search from taint-function wrapper]\n");
  for (auto &SrcSiteIt : SourceWrapperSmryMap) {
    auto *SrcSite = SrcSiteIt.first;

    for (auto &SrcNoteIt : SrcSiteIt.second) {
      auto *SrcNode = dyn_cast<GuardedValueFlowNode>(SrcNoteIt.first);
      assert(SrcNode && SrcSite);

      GSAF_DEBUG_TRACE(Ctx,
                       dbgs() << "\t [Search from taint-function wrapper (node) -> "
                              << *SrcNode << "]\n");
      GSAF_DEBUG_TRACE(Ctx,
                       dbgs() << "\t [Search from taint-function wrapper (site) -> "
                              << *SrcSite << "]\n");

      if (Ctx.Vuln->checkNode(SrcNode, Ctx.TraceBuilder)) {
        GSAF_DEBUG_TRACE(Ctx,
                         dbgs() << "\t " << GSAF_SKIP_STR << *SrcNode << "...\n");
        continue;
      }

      Ctx.ensureSolver();
      Ctx.pushState();
      Ctx.TraceBuilder.push();
      Ctx.Solver->push();
      Ctx.Solver->addAll(Ctx.Solver->getDataDeps(SrcNode));
      Ctx.Solver->addAll(Ctx.Solver->getCtrlDeps(SrcNode));
      if (SrcNode->getParentBasicBlock() != SrcSite->getParentBasicBlock()) {
        Ctx.Solver->addAll(
            Ctx.Solver->getCtrlDeps(SrcSite->getParentBasicBlock(), Ctx.Graph));
      }

      Ctx.TraceBuilder.add(SrcNode);

      auto &SmrySet = SrcNoteIt.second;
      SummaryInliner::InSummaryCheckCache CheckCache;
      for (InputSummary *Smry : SmrySet) {
        initSrcGoalTracking(SrcNode, SrcSite, /*IncludeBackwardSearch=*/true);
        Inliner.inlineCalleeInSummary(*this, SrcSite, Smry,
                                      std::make_pair(SrcNode, SrcSite),
                                      SrcNode, 0, 1, &CheckCache, nullptr);
        clearSrcGoalTracking();
      }

      Ctx.Solver->pop();
      Ctx.TraceBuilder.pop();
      Ctx.popState();
    }
  }

  // Search from arguments (only produces interprocedural summaries for callers).
  GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t [Search from arguments]\n");
  if (HasCaller) {
    for (auto ArgIt = Ctx.Graph->arg_begin(), E = Ctx.Graph->arg_end();
         ArgIt != E; ++ArgIt) {
      auto *ArgNode = *ArgIt;

      if (!GSAFOptions::EnableSideEffectSource &&
          nodeOfKind<GuardedValueFlowNode::Kind::PseudoArgument,
                     GuardedValueFlowNode>(ArgNode)) {
        continue;
      }

      const bool IsCommonArg =
          nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                     GuardedValueFlowNode>(ArgNode);
      const auto &ReachSet = IsCommonArg ? Ctx.CanReachCommonArgSite
                                         : Ctx.CanReachAnyRelevantSite;
      if (!ReachSet.count(ArgNode))
        continue;

      GSAF_DEBUG_TRACE(Ctx,
                       dbgs() << "\t [Search from arguments -> " << *ArgNode
                              << "]\n");

      if (Ctx.Vuln->checkNode(ArgNode, Ctx.TraceBuilder)) {
        GSAF_DEBUG_TRACE(Ctx,
                         dbgs() << "\t " << GSAF_SKIP_STR << *ArgNode << "...\n");
        continue;
      }

      Ctx.ensureSolver();
      Ctx.pushState();
      Ctx.TraceBuilder.push();
      Ctx.Solver->push();

      Ctx.TraceBuilder.add(ArgNode);
      Ctx.TraceBuilder.add(nullptr);

      if (!Inliner.summarizeArgumentDAG(ArgNode)) {
        bottomUpDepthFirstSearch(ArgNode, nullptr,
                                 std::make_pair(ArgNode, nullptr), 0);
      }

      Ctx.Solver->pop();
      Ctx.TraceBuilder.pop();
      Ctx.popState();
    }
  }

  // Search from call site outputs.
  GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t [Search from SourceOutSmryVec]\n");
  for (auto &SrcOutSmryIt : SourceOutSmryVec) {
    auto *CallSiteOutput = SrcOutSmryIt.first;
    auto *OutSmry = SrcOutSmryIt.second;
    assert(!isa<GuardedValueFlowArgumentNode>(OutSmry->getSourceNode()));

    if (!Ctx.CanReachAnyRelevantSite.count(CallSiteOutput))
      continue;

    GSAF_DEBUG_TRACE(Ctx,
                     dbgs() << "\t [Search from SourceOutSmryVec -> "
                            << *CallSiteOutput << "]\n");

    Ctx.ensureSolver();
    auto Src = std::make_pair(CallSiteOutput, callSite(CallSiteOutput));
    initSrcGoalTracking(CallSiteOutput, callSite(CallSiteOutput),
                        /*IncludeBackwardSearch=*/false);
    Inliner.inlineCalleeOutSummary(*this, callSite(CallSiteOutput), OutSmry,
                                   CallSiteOutput, Src,
                                   OutSmry->getInlineDepth() + 1);
    clearSrcGoalTracking();
  }

  Inliner.buildReturnSymbolicSummary();
  Inliner.finalizeSummary();
}

Traversal::ForwardVisitState
Traversal::captureForwardState(unsigned InlineDepth) const {
  ForwardVisitState State;
  State.InlineDepth = InlineDepth;
  const auto &Base = Ctx.Solver->pendingAssertions();
  if (Base.size() > ForwardRootBaseCount) {
    State.ExtraBaseAsts.reserve(Base.size() - ForwardRootBaseCount);
    for (size_t I = ForwardRootBaseCount; I < Base.size(); ++I) {
      State.ExtraBaseAsts.push_back(static_cast<Z3_ast>(
          const_cast<SMTExpr &>(Base[I]).getZ3Expr()));
    }
    std::sort(State.ExtraBaseAsts.begin(), State.ExtraBaseAsts.end());
    State.ExtraBaseAsts.erase(
        std::unique(State.ExtraBaseAsts.begin(), State.ExtraBaseAsts.end()),
        State.ExtraBaseAsts.end());
  }
  const auto &NonSym = Ctx.NonSymDepsCache.getCacheVector();
  const auto &Symb = Ctx.SymbDepsCache.getCacheVector();
  if (NonSym.size() > ForwardRootNonSymCount ||
      Symb.size() > ForwardRootSymbCount) {
    State.ExtraDeferred.reserve(
        (NonSym.size() > ForwardRootNonSymCount
             ? NonSym.size() - ForwardRootNonSymCount
             : 0) +
        (Symb.size() > ForwardRootSymbCount
             ? Symb.size() - ForwardRootSymbCount
             : 0));
    SummaryBase::SMTReadLock();
    for (size_t I = ForwardRootNonSymCount; I < NonSym.size(); ++I) {
      if (!NonSym[I].constraints)
        continue;
      if (NonSym[I].constraints->isApp() && NonSym[I].constraints->isTrue())
        continue;
      State.ExtraDeferred.emplace_back(
          false, static_cast<Z3_ast>(NonSym[I].constraints->getZ3Expr()),
          NonSym[I].suffix);
    }
    for (size_t I = ForwardRootSymbCount; I < Symb.size(); ++I) {
      if (!Symb[I].constraints)
        continue;
      if (Symb[I].constraints->isApp() && Symb[I].constraints->isTrue())
        continue;
      State.ExtraDeferred.emplace_back(
          true, static_cast<Z3_ast>(Symb[I].constraints->getZ3Expr()),
          Symb[I].suffix);
    }
    SummaryBase::SMTReadUnlock();
    std::sort(State.ExtraDeferred.begin(), State.ExtraDeferred.end());
    State.ExtraDeferred.erase(
        std::unique(State.ExtraDeferred.begin(), State.ExtraDeferred.end()),
        State.ExtraDeferred.end());
  }
  return State;
}

bool Traversal::forwardStateSubsumes(const ForwardVisitState &Earlier,
                                      const ForwardVisitState &Current,
                                      bool StrictOnly) const {
  if (Earlier.InlineDepth > Current.InlineDepth)
    return false;
  if (Earlier.ExtraBaseAsts.size() > Current.ExtraBaseAsts.size())
    return false;
  if (Earlier.ExtraDeferred.size() > Current.ExtraDeferred.size())
    return false;
  for (Z3_ast Ast : Earlier.ExtraBaseAsts) {
    if (!Ctx.Solver->containsAssertion(Ast))
      return false;
  }
  if (!std::includes(Current.ExtraDeferred.begin(), Current.ExtraDeferred.end(),
                     Earlier.ExtraDeferred.begin(),
                     Earlier.ExtraDeferred.end())) {
    return false;
  }
  if (!StrictOnly)
    return true;
  return Earlier.InlineDepth < Current.InlineDepth ||
         Earlier.ExtraBaseAsts.size() < Current.ExtraBaseAsts.size() ||
         Earlier.ExtraDeferred.size() < Current.ExtraDeferred.size();
}

bool Traversal::forwardStateEquals(const ForwardVisitState &A,
                                   const ForwardVisitState &B) const {
  return A.InlineDepth == B.InlineDepth &&
         A.ExtraBaseAsts == B.ExtraBaseAsts &&
         A.ExtraDeferred == B.ExtraDeferred;
}

void Traversal::runForwardSearch(const GuardedValueFlowNode *StartNode,
                                 Vulnerability::ValueSitePairType Src,
                                 unsigned InlineDepth) {
  ForwardBottomUpVisited.clear();
  ForwardCSOPlanned.clear();
  ForwardRootBaseCount = Ctx.Solver->pendingAssertions().size();
  ForwardRootNonSymCount = Ctx.NonSymDepsCache.size();
  ForwardRootSymbCount = Ctx.SymbDepsCache.size();
  ForwardSearchSubsumptionActive = true;
  auto Guard = make_scope_exit([&] {
    ForwardSearchSubsumptionActive = false;
    ForwardBottomUpVisited.clear();
    ForwardCSOPlanned.clear();
  });

  // Pass 1: explore the intraprocedural downward DAG first so all direct
  // bottomUpDepthFirstSearch visits and minimal CallSiteOutput states are
  // recorded before expanding callee OutputSummary chains.
  Ctx.pushState();
  Ctx.TraceBuilder.push();
  Ctx.Solver->push();
  search(StartNode, nullptr, Src, InlineDepth, /*AllowCSOInline=*/false);
  Ctx.Solver->pop();
  Ctx.TraceBuilder.pop();
  Ctx.popState();

  if (allGoalsReportedForCurrentSrc() || ForwardCSOPlanned.empty())
    return;

  // Pass 2: expand planned CallSiteOutput summaries while skipping any revisit
  // subsumed by an earlier strictly weaker or already-explored state.
  search(StartNode, nullptr, Src, InlineDepth, /*AllowCSOInline=*/true);
}

void Traversal::search(const GuardedValueFlowNode *Node,
                       const GuardedValueFlowNode *PrevNode,
                       Vulnerability::ValueSitePairType Src,
                       unsigned InlineDepth, bool AllowCSOInline) {
  if (allGoalsReportedForCurrentSrc())
    return;
  if (Ctx.UnsatBlocks.contains(Node->getParentBasicBlock()))
    return;
  auto Key = std::make_tuple(Node, Src.first, Src.second);
  if (!ActiveForwardSearch.insert(Key).second)
    return;
  auto ActiveGuard =
      make_scope_exit([&] { ActiveForwardSearch.erase(Key); });

  GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t >Visiting[dw]: " << *Node << "...\n");
  if (Ctx.Vuln->checkNode(Node, Ctx.TraceBuilder)) {
    GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t " << GSAF_SKIP_STR << *Node
                                 << " by filtering nodes...\n");
    return;
  }

  if (PrevNode) {
    auto DepsCond = Ctx.Solver->getDepsPair(PrevNode, Node);
    bool AddedDeps = !DepsCond.first.empty() || !DepsCond.second.empty();
    Ctx.Solver->addAll(DepsCond.first);
    Ctx.Solver->addAll(DepsCond.second);
    const bool BlockChanged =
        Node->getParentBasicBlock() != PrevNode->getParentBasicBlock();
    if (BlockChanged) {
      auto NodeCtrl = Ctx.Solver->getCtrlDeps(Node);
      if (!NodeCtrl.empty())
        AddedDeps = true;
      Ctx.Solver->addAll(NodeCtrl);
    }
    if (AddedDeps &&
        (BlockChanged ||
         PrevNode->getKind() == GuardedValueFlowNode::Kind::LoadMemory ||
         isa<GuardedValueFlowPhiNode>(PrevNode))) {
      if (Ctx.Solver->check() == SMTSolver::SMTRT_Unsat)
        return;
    }
  }
  Inliner.inlineReturnSymbolicSummary(Src);
  Ctx.TraceBuilder.add(Node);

  bool ShouldRunBottomUp = true;
  ForwardVisitState CurState;
  bool HasCurState = false;
  if (ForwardSearchSubsumptionActive) {
    CurState = captureForwardState(InlineDepth);
    HasCurState = true;
    auto &Visited = ForwardBottomUpVisited[Node];
    for (const auto &Earlier : Visited) {
      if (forwardStateSubsumes(Earlier, CurState, /*StrictOnly=*/false)) {
        ShouldRunBottomUp = false;
        break;
      }
    }
    if (ShouldRunBottomUp && Visited.size() < 64)
      Visited.push_back(CurState);
  }

  if (ShouldRunBottomUp) {
    Ctx.pushState();
    Ctx.TraceBuilder.push();
    Ctx.Solver->push();

    bottomUpDepthFirstSearch(Node, PrevNode, Src, InlineDepth);

    Ctx.Solver->pop();
    Ctx.TraceBuilder.pop();
    Ctx.popState();
  }

  if (allGoalsReportedForCurrentSrc())
    return;

  if (const auto *CSO = dyn_cast<GuardedValueFlowCallOutputNode>(Node)) {
    if (ForwardSearchSubsumptionActive) {
      if (!HasCurState) {
        CurState = captureForwardState(InlineDepth);
        HasCurState = true;
      }
      auto &Planned = ForwardCSOPlanned[CSO];
      if (!AllowCSOInline) {
        bool Subsumed = false;
        for (const auto &Earlier : Planned) {
          if (forwardStateSubsumes(Earlier, CurState, /*StrictOnly=*/false)) {
            Subsumed = true;
            break;
          }
        }
        if (!Subsumed && Planned.size() < 64) {
          CurState.Expanded = false;
          Planned.push_back(std::move(CurState));
        }
        return;
      }

      for (const auto &Earlier : Planned) {
        if (forwardStateSubsumes(Earlier, CurState, /*StrictOnly=*/true))
          return;
      }
      bool FoundEqual = false;
      for (auto &Earlier : Planned) {
        if (forwardStateEquals(Earlier, CurState)) {
          if (Earlier.Expanded)
            return;
          Earlier.Expanded = true;
          FoundEqual = true;
          break;
        }
      }
      if (!FoundEqual && Planned.size() < 64) {
        CurState.Expanded = true;
        Planned.push_back(std::move(CurState));
      }
    } else if (!AllowCSOInline) {
      return;
    }

    GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t >It is a cso, inlining cso summaries...\n");

    const auto &OutputSmryMap = Inliner.outputSummaries();
    auto *GraphCS = callSite(CSO);
    for (auto CalleeIt = GraphCS->getCallees().begin(),
              CalleeEnd = GraphCS->getCallees().end();
         CalleeIt != CalleeEnd; ++CalleeIt) {
      Function *Callee = *CalleeIt;

      for (auto InputIt = GraphCS->input_begin(Callee),
                E = GraphCS->input_end(Callee);
           InputIt != E; ++InputIt) {
        auto *ActualNode = (*InputIt).InputNode;

        auto OutSmryIt =
            OutputSmryMap.find(std::make_tuple(ActualNode, CSO, Callee));
        if (OutSmryIt == OutputSmryMap.end())
          continue;

        for (auto *CalleeOutSmry : OutSmryIt->second) {
          Inliner.inlineCalleeOutSummary(
              *this, GraphCS, CalleeOutSmry, CSO, Src,
              std::max<unsigned>(CalleeOutSmry->getInlineDepth() + 1,
                                 InlineDepth + 1),
              1);
        }
      }
    }
  } else {
    std::set<const GuardedValueFlowNode *> VisitedChildren;
    for (size_t I = 0; I < Node->getNumChildren(); ++I) {
      auto *Child = Node->getChild(I);

      if (VisitedChildren.count(Child))
        continue;

      if (isa<GuardedValueFlowRegionNode>(Child))
        continue;

      if (const auto *Opcode = dyn_cast<GuardedValueFlowOpcodeNode>(Child)) {
        if (!(Opcode->getOpcodeKind() ==
              GuardedValueFlowOpcodeNode::OpcodeKind::GetElementPtr) &&
            !(Opcode->getKind() == GuardedValueFlowNode::Kind::CastOpcode) &&
            !(Opcode->getOpcodeKind() ==
              GuardedValueFlowOpcodeNode::OpcodeKind::Select)) {
          continue;
        }
      }

      if (const auto *Opcode = dyn_cast<GuardedValueFlowOpcodeNode>(Node)) {
        if ((Opcode->getOpcodeKind() ==
             GuardedValueFlowOpcodeNode::OpcodeKind::Select) &&
            Opcode->getOperand(0) == Child) {
          continue;
        }

        if ((Opcode->getOpcodeKind() ==
             GuardedValueFlowOpcodeNode::OpcodeKind::GetElementPtr) &&
            Opcode->getOperand(0) != Child) {
          continue;
        }
      }

      VisitedChildren.insert(Child);

      Ctx.pushState();
      Ctx.TraceBuilder.push();
      Ctx.Solver->push();

      search(Child, Node, Src, InlineDepth, AllowCSOInline);

      Ctx.Solver->pop();
      Ctx.TraceBuilder.pop();
      Ctx.popState();
    }
  }
}

void Traversal::bottomUpDepthFirstSearch(const GuardedValueFlowNode *Node,
                                         const GuardedValueFlowNode *PrevNode,
                                         Vulnerability::ValueSitePairType Src,
                                         unsigned InlineDepth) {
  if (allGoalsReportedForCurrentSrc())
    return;
  const bool IsCommonArgSrc =
      !Src.second && nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                                GuardedValueFlowNode>(Src.first);
  const auto &ReachSet = IsCommonArgSrc ? Ctx.CanReachCommonArgSite
                                        : Ctx.CanReachAnyRelevantSite;
  if (Ctx.RelevantNodesBuilt && !ReachSet.count(Node))
    return;

  auto Key = std::make_tuple(Node, Src.first, Src.second);
  if (!ActiveBackwardSearch.insert(Key).second)
    return;
  auto ActiveGuard =
      make_scope_exit([&] { ActiveBackwardSearch.erase(Key); });

  Ctx.TimeChecker->check();
  GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t >Visiting[up]: " << *Node << "...\n");
  GSAF_DEBUG_CONSTRAINTS(Ctx, dbgs() << smtText(Ctx.Solver->assertions()) << "\n");

  if (PrevNode && PrevNode->containsParent(Node)) {
    auto DepsCond = Ctx.Solver->getDepsPair(Node, PrevNode);
    Ctx.Solver->addAll(DepsCond.first);
    Ctx.Solver->addAll(DepsCond.second);
  } else {
    auto DepsCond = Ctx.Solver->getDepsPair(Node, nullptr);
    Ctx.Solver->addAll(DepsCond.first);
    Ctx.Solver->addAll(DepsCond.second);
  }
  Inliner.inlineReturnSymbolicSummary(Src);

  if (Ctx.TraceBuilder.recentObj() != Node)
    Ctx.TraceBuilder.add(Node);

  bool BasePrefixVerifiedSat = false;
  std::unordered_map<const BasicBlock *, BlockCheckEntry> BlockResultMap;
  for (auto UIt = Node->useSites().begin(), UE = Node->useSites().end();
       UIt != UE; ++UIt) {
    auto *UseSite = *UIt;
    if (const auto *RN = dyn_cast<GuardedValueFlowReturnNode>(Node)) {
      assert(PrevNode && PrevNode->containsParent(Node));
      if (!std::any_of(
              RN->incomingReturns().begin(), RN->incomingReturns().end(),
              [&](const GuardedValueFlowReturnNode::ReturnIncoming &Incoming) {
                return Incoming.value == PrevNode && Incoming.site == UseSite;
              })) {
        continue;
      }
    }

    GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t\t >Detected User: " << *UseSite << "\n");

    auto UTy = Ctx.Vuln->checkSite(UseSite, Ctx.TraceBuilder);
    if (UTy == Vulnerability::ST_Others) {
      GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t\t\t >Insensitive!\n");
      continue;
    }

    if (UTy == Vulnerability::ST_Call &&
        !Inliner.hasSummary(dyn_cast<GuardedValueFlowCallSite>(UseSite), Node,
                            IsCommonArgSrc)) {
      GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t\t\t >No summary! \n");
      continue;
    }

    if (ActiveSrcGoalTracking && canReport(Src) &&
        UTy == Vulnerability::ST_Sink &&
        ReportedDirectSinks.count(std::make_pair(Node, UseSite))) {
      continue;
    }

    if (Ctx.UnsatBlocks.contains(UseSite->getParentBasicBlock()))
      continue;

    Ctx.Solver->push();
    Ctx.pushState();

    BasicBlock *AnchorBB = Node->getParentBasicBlock();
    if (isa<GuardedValueFlowReturnNode>(Node) && PrevNode &&
        PrevNode->getParentBasicBlock()) {
      AnchorBB = PrevNode->getParentBasicBlock();
    }
    if (UseSite->getParentBasicBlock() != AnchorBB) {
      auto Deps = ctrlDepsPair(*Ctx.Solver, UseSite->getParentBasicBlock(),
                               Ctx.Graph, AnchorBB);
      Ctx.Solver->addAll(Deps.first);
      Ctx.Solver->addAll(Deps.second);
    }
    Inliner.inlineReturnSymbolicSummary(Src);

    const std::vector<Z3_ast> *VerifiedPrereqAsts = nullptr;
    bool BlockUnreachable = false;
    int PostUTyMask = checkUseSite(Node, UseSite, BlockResultMap, true,
                                   &VerifiedPrereqAsts, &BlockUnreachable);

    Ctx.Solver->push();

    if (PostUTyMask && canReport(Src) && UTy == Vulnerability::ST_Sink) {
      Ctx.TraceBuilder.push();
      Ctx.TraceBuilder.add(UseSite);
      auto Trace = Ctx.TraceBuilder.snapshot();
      Ctx.TraceBuilder.pop();

      if (tryReport(Trace))
        markDirectSinkReported(Node, UseSite);

      Ctx.Solver->pop();
    } else {
      Ctx.Solver->pop();

      if (PostUTyMask) {
        BasePrefixVerifiedSat = true;
        processUseSite(Src, Node, UseSite, UTy, InlineDepth,
                       VerifiedPrereqAsts);
      } else {
        GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t\t\t >Checking unsat!\n");
        if (Node->getParentBasicBlock() == UseSite->getParentBasicBlock()) {
          Ctx.Solver->pop();
          Ctx.popState();
          return;
        }
      }
    }

    Ctx.Solver->pop();
    Ctx.popState();

    if (BlockUnreachable) {
      BasicBlock *DeadBB = UseSite->getParentBasicBlock();
      Ctx.UnsatBlocks.add(DeadBB);
      for (BasicBlock *DomBB : properlyDominatedBlocks(Ctx.DT, DeadBB))
        Ctx.UnsatBlocks.add(DomBB);
    }

    if (!PostUTyMask && !BasePrefixVerifiedSat) {
      auto BaseRes = Ctx.Solver->check();
      if (BaseRes == SMTSolver::SMTRT_Unsat)
        return;
      if (BaseRes == SMTSolver::SMTRT_Sat)
        BasePrefixVerifiedSat = true;
    }

    if (allGoalsReportedForCurrentSrc())
      return;
  }

  auto FlowParents = valueFlowParents(Node, GSAFOptions::EnableArithmeticFlow);
  if (Ctx.RelevantNodesBuilt) {
    FlowParents.erase(
        std::remove_if(FlowParents.begin(), FlowParents.end(),
                       [&](const GuardedValueFlowNode *P) {
                         return P == PrevNode || !ReachSet.count(P);
                       }),
        FlowParents.end());
  }
  for (auto It = FlowParents.begin(), Next = It, E = FlowParents.end(); It != E;
       It = Next) {
    ++Next;
    const GuardedValueFlowNode *ParentNode = *It;
    if (ParentNode == PrevNode)
      continue;

    if (Ctx.UnsatBlocks.contains(ParentNode->getParentBasicBlock())) {
      GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t " << GSAF_SKIP_STR << *ParentNode
                                   << " by scoped unsat block...\n");
      continue;
    }

    auto ResIt = BlockResultMap.find(ParentNode->getParentBasicBlock());
    if (ResIt != BlockResultMap.end() &&
        ResIt->second.Result != SMTSolver::SMTRT_Sat) {
      GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t " << GSAF_SKIP_STR << *ParentNode
                                   << " by cached results...\n");
      continue;
    }

    if (Ctx.Vuln->checkNode(ParentNode, Ctx.TraceBuilder)) {
      GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t " << GSAF_SKIP_STR << *ParentNode
                                   << " by filtering nodes...\n");
      continue;
    }

    if (Next != E) {
      Ctx.TraceBuilder.push();
      Ctx.Solver->push();
      Ctx.pushState();
    }

    bottomUpDepthFirstSearch(ParentNode, Node, Src, InlineDepth);

    if (Next != E) {
      Ctx.Solver->pop();
      Ctx.TraceBuilder.pop();
      Ctx.popState();
    }
  }
}

int Traversal::checkUseSite(
    const GuardedValueFlowNode *Node, const GuardedValueFlowSite *UseSite,
    std::unordered_map<const BasicBlock *, BlockCheckEntry> &BlockResultMap,
    bool UseCache, const std::vector<Z3_ast> **VerifiedPrereqAsts,
    bool *OutBlockUnreachable) {
  if (VerifiedPrereqAsts)
    *VerifiedPrereqAsts = nullptr;
  if (OutBlockUnreachable)
    *OutBlockUnreachable = false;
  BasicBlock *UseSiteBlock = UseSite->getParentBasicBlock();

  if (Ctx.UnsatBlocks.contains(UseSiteBlock))
    return 0;

  auto Result = SMTSolver::SMTRT_Uncheck;
  BlockCheckEntry *CachedEntry = nullptr;

  if (UseCache) {
    auto ResultIt = BlockResultMap.find(UseSiteBlock);
    if (ResultIt != BlockResultMap.end()) {
      CachedEntry = &ResultIt->second;
      Result = CachedEntry->Result;
    }
  }

  int SiteCanReach = 1;

  switch (Result) {
  case SMTSolver::SMTRT_Uncheck: {
    Ctx.Solver->push();

    SMTExprVec Prereq = Ctx.Solver->getSMTFactory().createEmptySMTExprVec();
    Ctx.Vuln->setPrerequisites(Ctx.Solver, UseSite, Ctx.TraceBuilder, Prereq);
    const bool HasPrereq = !Prereq.empty();
    Ctx.Solver->addAll(Prereq);
    auto CheckRes = Ctx.Solver->check();
    if (CheckRes == SMTSolver::SMTRT_Unknown) {
      Ctx.Solver->pop();
      Ctx.TimeChecker->checkNow();
      return 0;
    }

    auto &Entry = BlockResultMap[UseSiteBlock];
    Entry.Result =
        (CheckRes == SMTSolver::SMTRT_Sat ? SMTSolver::SMTRT_Sat
                                          : SMTSolver::SMTRT_Unsat);
    if (CheckRes == SMTSolver::SMTRT_Sat) {
      Entry.HasPrereqAsts = true;
      Entry.PrereqAsts = canonicalExprAsts(Prereq);
      if (VerifiedPrereqAsts)
        *VerifiedPrereqAsts = &Entry.PrereqAsts;
    } else {
      Entry.HasPrereqAsts = false;
      Entry.PrereqAsts.clear();
      SiteCanReach = 0;
    }

    if (Node->getParentBasicBlock() == UseSiteBlock) {
      auto DominanceRange5 = properlyDominatedBlocks(Ctx.PDT, UseSiteBlock);
      for (auto I = DominanceRange5.begin(), E = DominanceRange5.end(); I != E;
           ++I) {
        auto &DomEntry = BlockResultMap[*I];
        DomEntry.Result =
            (CheckRes == SMTSolver::SMTRT_Sat ? SMTSolver::SMTRT_Sat
                                              : SMTSolver::SMTRT_Unsat);
        DomEntry.HasPrereqAsts = false;
        DomEntry.PrereqAsts.clear();
      }
    }

    if (CheckRes != SMTSolver::SMTRT_Sat) {
      auto DominanceRange6 = properlyDominatedBlocks(Ctx.DT, UseSiteBlock);
      for (auto I = DominanceRange6.begin(), E = DominanceRange6.end(); I != E;
           ++I) {
        auto &DomEntry = BlockResultMap[*I];
        DomEntry.Result = SMTSolver::SMTRT_Unsat;
        DomEntry.HasPrereqAsts = false;
        DomEntry.PrereqAsts.clear();
      }
    }
    Ctx.Solver->pop();

    if (CheckRes == SMTSolver::SMTRT_Unsat && OutBlockUnreachable) {
      if (!HasPrereq || Ctx.Solver->check() == SMTSolver::SMTRT_Unsat)
        *OutBlockUnreachable = true;
    }
  } break;
  case SMTSolver::SMTRT_Sat:
    if (VerifiedPrereqAsts && CachedEntry && CachedEntry->HasPrereqAsts)
      *VerifiedPrereqAsts = &CachedEntry->PrereqAsts;
    break;
  case SMTSolver::SMTRT_Unsat:
  case SMTSolver::SMTRT_Unknown:
    SiteCanReach = 0;
    break;
  }
  return SiteCanReach;
}

void Traversal::processUseSite(
    Vulnerability::ValueSitePairType Src, const GuardedValueFlowNode *Node,
    const GuardedValueFlowSite *UseSite, Vulnerability::SiteType USTy,
    unsigned InlineDepth, const std::vector<Z3_ast> *VerifiedPrereqAsts) {
  auto *SrcNode = Src.first;
  auto *SrcSite = Src.second;

  if ((USTy & Vulnerability::ST_Return)) {
    GSAF_DEBUG_TRACE(Ctx,
                     dbgs() << "\t\t *Detected Ret-Inst: " << *UseSite << "\n");
    GSAF_DEBUG_CONSTRAINTS(Ctx, dbgs() << GSAF_OUT_SUMMARY_SEP_START << "\n");
    GSAF_DEBUG_CONSTRAINTS(
        Ctx, dbgs() << smtText(Ctx.Solver->assertions()) << "\n");
    GSAF_DEBUG_CONSTRAINTS(Ctx, dbgs() << GSAF_OUT_SUMMARY_SEP_END << "\n");

    Ctx.TraceBuilder.push();
    Ctx.TraceBuilder.add(UseSite);

    OutputSummary *OutSmry = Inliner.createOutputSummary(
        Ctx.Solver->assertions(), Ctx.TraceBuilder.snapshot(),
        &Ctx.Solver->getUsedFunctionArguments(), InlineDepth);
    Inliner.addCachedConstraintsToSummary(OutSmry);

    GSAF_DEBUG_TRACE(Ctx, dbgs() << *OutSmry << "\n");

    Ctx.Smry->OutSmrys[Node].insert(OutSmry);
    Ctx.TraceBuilder.pop();
  }

  if ((USTy & Vulnerability::ST_Sink)) {
    GSAF_DEBUG_TRACE(Ctx,
                     dbgs() << "\t\t *Detected Sink-Inst: " << *UseSite << "\n");

    Ctx.TraceBuilder.push();
    Ctx.TraceBuilder.add(UseSite);

    InputSummary *InSmry = Inliner.createInputSummary(
        Ctx.Solver->assertions(), Ctx.TraceBuilder.snapshot(),
        &Ctx.Solver->getUsedFunctionArguments(), InlineDepth);
    Inliner.addCachedConstraintsToSummary(InSmry);

    GSAF_DEBUG_TRACE(Ctx, dbgs() << *InSmry << "\n");

    Ctx.Smry
        ->InSmrys[(isa<GuardedValueFlowArgumentNode>(SrcNode) && !SrcSite)
                      ? SrcNode
                      : nullptr]
        .insert(InSmry);

    Ctx.TraceBuilder.pop();
  }

  if ((USTy & Vulnerability::ST_Call)) {
    GSAF_DEBUG_TRACE(Ctx,
                     dbgs() << "\t\t *Detected Call-Inst: " << *UseSite << "\n");

    auto *GraphCS = dyn_cast<GuardedValueFlowCallSite>(UseSite);
    if (!GraphCS) {
      errs() << *UseSite << "\n";
      llvm_unreachable("ST_Call is not a call site");
    }

    const auto &InputSmryMap = Inliner.inputSummaries();
    const auto &SourceWrapperSmryMap = Inliner.sourceWrapperSummaries();
    const auto &OutputSmryMap = Inliner.outputSummaries();

    auto TaintV = Ctx.asTaintStyle();
    if (!TaintV ||
        !TaintV->isSinkFunction(
            Ctx.Graph, dyn_cast<GuardedValueFlowArgumentNode>(SrcNode))) {
      if (!SrcSite || Ctx.Parent->isReachable(SrcSite->getInstruction(),
                                              UseSite->getInstruction())) {
        auto InSmryIt = InputSmryMap.find(std::make_pair(Node, GraphCS));
        if (InSmryIt != InputSmryMap.end()) {
          SummaryInliner::InSummaryCheckCache CheckCache;
          for (auto *CalleeInSmry : InSmryIt->second) {
            Inliner.inlineCalleeInSummary(
                *this, GraphCS, CalleeInSmry, Src, Node,
                std::max<unsigned>(CalleeInSmry->getInlineDepth() + 1,
                                   InlineDepth),
                0, &CheckCache, VerifiedPrereqAsts);
          }
        }
        GSAF_DEBUG_TRACE(
            Ctx,
            dbgs() << "\t\t ---------------------------------------------\n");
      }
    }

    if (Ctx.isTaintStyle() && isa<GuardedValueFlowArgumentNode>(SrcNode) &&
        !SrcSite) {
      auto SourceWrapperIt = SourceWrapperSmryMap.find(GraphCS);
      if (SourceWrapperIt != SourceWrapperSmryMap.end()) {
        auto SmryIt = SourceWrapperIt->second.find(Node);
        if (SmryIt != SourceWrapperIt->second.end()) {
          SummaryInliner::InSummaryCheckCache CheckCache;
          for (auto *CalleeInSmry : SmryIt->second) {
            GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t\t " << GSAF_TAINT_WRAPPER_STR
                                         << "[A]\n");
            Inliner.inlineCalleeInSummary(
                *this, GraphCS, CalleeInSmry, Src, Node,
                std::max<unsigned>(CalleeInSmry->getInlineDepth() + 1,
                                   InlineDepth),
                2, &CheckCache, VerifiedPrereqAsts);
          }
        }
      }

      auto SrcIt = Ctx.Sources.find(GraphCS);
      if (SrcIt != Ctx.Sources.end() && SrcIt->second.count(Node)) {
        Ctx.TraceBuilder.push();
        Ctx.TraceBuilder.add(UseSite);

        GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t\t " << GSAF_TAINT_WRAPPER_STR
                                     << "[B]\n");

        InputSummary *InSmry = Inliner.createInputSummary(
            Ctx.Solver->assertions(), Ctx.TraceBuilder.snapshot(),
            &Ctx.Solver->getUsedFunctionArguments(), InlineDepth);
        Inliner.addCachedConstraintsToSummary(InSmry);

        GSAF_DEBUG_TRACE(Ctx, dbgs() << *InSmry << "\n");

        Ctx.Smry->TaintSourceWrapperSmrys[SrcNode].insert(InSmry);
        Ctx.TraceBuilder.pop();
      }
    }

    const bool IsCommonArgSrc =
        !Src.second && nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                                  GuardedValueFlowNode>(Src.first);
    const auto &ReachSet = IsCommonArgSrc ? Ctx.CanReachCommonArgSite
                                          : Ctx.CanReachAnyRelevantSite;
    for (auto CalleeIt = GraphCS->getCallees().begin(),
              CalleeEnd = GraphCS->getCallees().end();
         CalleeIt != CalleeEnd; ++CalleeIt) {
      Function *Callee = *CalleeIt;
      auto NativeRange1 = callOutputs(GraphCS, Callee);
      for (auto OutputIt = NativeRange1.begin(), E = NativeRange1.end();
           OutputIt != E; ++OutputIt) {
        auto *OutputNode = *OutputIt;
        if (Ctx.RelevantNodesBuilt && !ReachSet.count(OutputNode))
          continue;

        auto OutSmryIt =
            OutputSmryMap.find(std::make_tuple(Node, OutputNode, Callee));
        if (OutSmryIt == OutputSmryMap.end())
          continue;

        for (auto *CalleeOutSmry : OutSmryIt->second) {
          Inliner.inlineCalleeOutSummary(
              *this, GraphCS, CalleeOutSmry, OutputNode, Src,
              std::max<unsigned>(CalleeOutSmry->getInlineDepth() + 1,
                                 InlineDepth));
        }
      }
    }

    GSAF_DEBUG_TRACE(
        Ctx, dbgs() << "\t\t *********************************************\n");
  }
}

bool Traversal::canReport(Vulnerability::ValueSitePairType Src) const {
  return !(isa<GuardedValueFlowArgumentNode>(Src.first) && !Src.second);
}

Z3_ast Traversal::pinTryReportExpr(const SMTExpr &Expr) {
  Z3_ast Ast = static_cast<Z3_ast>(const_cast<SMTExpr &>(Expr).getZ3Expr());
  TryReportPinnedExprs.emplace(Ast, Expr);
  return Ast;
}

bool Traversal::tryReport(std::shared_ptr<VulnerabilityTrace> Trace) {
  Ctx.TimeChecker->check();
  if (Ctx.SMTTimeChecker->isTimeOut())
    return false;

  if (Ctx.NonSymDepsCache.empty() && Ctx.SymbDepsCache.empty()) {
    SummaryBase::SMTWriteLock();
    Trace->setReported(true);
    Ctx.BugTraces.push_back(std::make_pair(1, Trace));
    SummaryBase::SMTWriteUnlock();
    return true;
  }

  auto recordTrace = [&]() {
    SummaryBase::SMTWriteLock();
    Trace->setReported(true);
    Ctx.BugTraces.push_back(std::make_pair(1, Trace));
    SummaryBase::SMTWriteUnlock();
  };

  std::vector<Z3_ast> OrderedAsts;
  SmallPtrSet<Z3_ast, 32> SeenOrderedAsts;
  bool HasNonTrueDeferred = false;

  auto appendOrderedAst = [&](const SMTExpr &Expr, bool IsDeferred) -> bool {
    if (Expr.isApp()) {
      if (Expr.isTrue())
        return true;
      if (Expr.isFalse())
        return false;
    }
    if (IsDeferred)
      HasNonTrueDeferred = true;
    Z3_ast Ast = pinTryReportExpr(Expr);
    if (SeenOrderedAsts.insert(Ast).second)
      OrderedAsts.push_back(Ast);
    return true;
  };

  const auto &BaseAssertions = Ctx.Solver->pendingAssertions();
  const auto &BaseScopeMarks = Ctx.Solver->scopeAssertionMarks();
  OrderedAsts.reserve(Ctx.NonSymDepsCache.size() + Ctx.SymbDepsCache.size() +
                      BaseAssertions.size());
  std::vector<size_t> TargetScopeMarks;
  TargetScopeMarks.reserve(BaseScopeMarks.size() + 3);
  TargetScopeMarks.push_back(0);

  for (const SummaryCacheItem &Item : Ctx.NonSymDepsCache.getCacheVector()) {
    SMTExpr Renamed = Inliner.getTranslatedRenamedSummary(Item);
    if (!appendOrderedAst(Renamed, true))
      return false;
  }

  for (const SummaryCacheItem &Item : Ctx.SymbDepsCache.getCacheVector()) {
    SMTExpr Renamed = Inliner.getTranslatedRenamedSummary(Item);
    if (!appendOrderedAst(Renamed, true))
      return false;
  }

  if (!HasNonTrueDeferred) {
    recordTrace();
    return true;
  }

  if (OrderedAsts.size() > TargetScopeMarks.back())
    TargetScopeMarks.push_back(OrderedAsts.size());

  size_t NextBaseMarkIdx = 0;
  for (size_t I = 0; I < BaseAssertions.size(); ++I) {
    while (NextBaseMarkIdx < BaseScopeMarks.size() &&
           BaseScopeMarks[NextBaseMarkIdx] <= I) {
      if (OrderedAsts.size() > TargetScopeMarks.back())
        TargetScopeMarks.push_back(OrderedAsts.size());
      ++NextBaseMarkIdx;
    }
    if (!appendOrderedAst(BaseAssertions[I], false))
      return false;
  }

  std::vector<Z3_ast> FullAsts = OrderedAsts;
  std::sort(FullAsts.begin(), FullAsts.end());

  auto FullIt = TryReportSatCache.find(FullAsts);
  if (FullIt != TryReportSatCache.end()) {
    if (FullIt->second) {
      recordTrace();
      return true;
    }
    return false;
  }

  if (!ThreadPool::get()->hasWorkers()) {
    Ctx.TimeChecker->suspend();
    Ctx.SMTTimeChecker->resume();

    if (!ReportSolver) {
      z3::context &Z3Ctx = Ctx.Fctry->getZ3Ctx();
      ReportSolver = std::make_unique<z3::solver>(
          Z3Ctx,
          Z3_mk_solver_for_logic(Z3Ctx, Z3_mk_string_symbol(Z3Ctx, "QF_BV")));
      unsigned ReportTimeoutMs =
          (SMTSolver::GlobalTimeout > 0)
              ? static_cast<unsigned>(SMTSolver::GlobalTimeout)
              : (GSAFOptions::Timeout * 1000U);
      if (ReportTimeoutMs > 0) {
        z3::params Z3Params(Z3Ctx);
        Z3Params.set("timeout", ReportTimeoutMs);
        ReportSolver->set(Z3Params);
      }
    }

    size_t LCP = 0;
    const size_t MinLen = std::min(ReportSolverStack.size(), OrderedAsts.size());
    while (LCP < MinLen && ReportSolverStack[LCP] == OrderedAsts[LCP])
      ++LCP;

    if (LCP < ReportSolverStack.size()) {
      unsigned NumPops = 0;
      size_t NewLen = ReportSolverStack.size();
      while (!ReportSolverScopeMarks.empty() && NewLen > LCP) {
        NewLen = ReportSolverScopeMarks.back();
        ReportSolverScopeMarks.pop_back();
        ++NumPops;
      }
      if (NewLen > LCP) {
        ReportSolver->reset();
        ReportSolverStack.clear();
        ReportSolverScopeMarks.clear();
      } else {
        if (NumPops > 0)
          ReportSolver->pop(NumPops);
        ReportSolverStack.resize(NewLen);
      }
    }

    size_t CurIdx = ReportSolverStack.size();
    const size_t TargetLen = OrderedAsts.size();
    if (CurIdx < TargetLen) {
      std::vector<size_t> PushPoints;
      PushPoints.push_back(CurIdx);
      for (size_t M : TargetScopeMarks) {
        if (M > CurIdx && M < TargetLen)
          PushPoints.push_back(M);
      }
      for (size_t PIdx = 0; PIdx < PushPoints.size(); ++PIdx) {
        const size_t Start = PushPoints[PIdx];
        const size_t End =
            (PIdx + 1 < PushPoints.size()) ? PushPoints[PIdx + 1] : TargetLen;
        ReportSolver->push();
        ReportSolverScopeMarks.push_back(Start);
        for (size_t I = Start; I < End; ++I) {
          ReportSolver->add(
              TryReportPinnedExprs.at(OrderedAsts[I]).getZ3Expr());
          ReportSolverStack.push_back(OrderedAsts[I]);
        }
      }
    }

    z3::check_result CheckRes = z3::unknown;
    try {
      CheckRes = ReportSolver->check();
    } catch (const z3::exception &) {
      CheckRes = z3::unknown;
    }

    const bool IsSat = (CheckRes == z3::sat);
    if (CheckRes != z3::unknown)
      TryReportSatCache.emplace(std::move(FullAsts), IsSat);

    if (IsSat)
      recordTrace();

    Ctx.SMTTimeChecker->suspend();
    Ctx.TimeChecker->resume();
    return IsSat;
  }

  SMTFactory *F = new SMTFactory;
  SMTSolver *S = new SMTSolver(F->createSMTSolverWithTactic("qfbv"));
  SMTExprVec *FullDep = new SMTExprVec(F->createEmptySMTExprVec());

  for (Z3_ast Ast : FullAsts)
    FullDep->push_back(F->translate(TryReportPinnedExprs.at(Ast)));

  TraceList<std::pair<int, std::shared_ptr<VulnerabilityTrace>>> *Reports =
      &Ctx.BugTraces;

  Ctx.TimeChecker->suspend();
  Ctx.SMTTimeChecker->resume();
  Ctx.Parent->ReportTasks.async([Trace, Reports, FullDep, F, S] {
    bool ShouldReport = true;

    if (!FullDep->empty()) {
      S->addAll(*FullDep);
      if (S->check() != SMTSolver::SMTRT_Sat)
        ShouldReport = false;
    }

    if (ShouldReport) {
      SummaryBase::SMTWriteLock();
      Trace->setReported(true);
      Reports->push_back(std::make_pair(1, Trace));
      SummaryBase::SMTWriteUnlock();
    }

    delete FullDep;
    delete S;
    delete F;
  });
  Ctx.SMTTimeChecker->suspend();
  Ctx.TimeChecker->resume();
  return false;
}

} // namespace lotus::gsaf
