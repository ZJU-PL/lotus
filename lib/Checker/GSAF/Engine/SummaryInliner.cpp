#include "Checker/GSAF/Engine/SummaryInliner.h"

#include "EngineDebug.h"
#include "Checker/GSAF/Engine/Traversal.h"
#include "Checker/GSAF/Support/GraphQueries.h"
#include "Solvers/SMT/LIBSMT/SMTModel.h"
#include "Utils/LLVM/StringUtils.h"

#include <algorithm>
#include <list>
#include <utility>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/raw_ostream.h>

namespace lotus::gsaf {
using namespace llvm;

namespace {

SMTExpr alignAndEqualExpr(SMTFactory &F, SMTExpr Lhs, SMTExpr Rhs) {
  auto toBool = [&](SMTExpr E) -> SMTExpr {
    if (E.isBool())
      return E;
    if (!E.isBitVector())
      return F.createBoolVal(true);
    uint64_t W = E.getBitVecSize();
    return W == 1 ? E.bv12bool() : (E != F.createBitVecVal(0, W));
  };
  if (Lhs.isBitVector() && Rhs.isBitVector()) {
    uint64_t LW = Lhs.getBitVecSize();
    uint64_t RW = Rhs.getBitVecSize();
    if (LW != RW) {
      uint64_t Target = std::max(LW, RW);
      if (LW < Target)
        Lhs = Lhs.basic_zext(Target - LW);
      else if (LW > Target)
        Lhs = Lhs.basic_extract(static_cast<unsigned>(Target - 1), 0);
      if (RW < Target)
        Rhs = Rhs.basic_zext(Target - RW);
      else if (RW > Target)
        Rhs = Rhs.basic_extract(static_cast<unsigned>(Target - 1), 0);
    }
    return Lhs == Rhs;
  }
  if (Lhs.isBool() && Rhs.isBool())
    return Lhs == Rhs;
  return toBool(Lhs) == toBool(Rhs);
}

template <class T>
void finalizeSummaryItem(
    std::map<const GuardedValueFlowNode *, std::set<T *, trace_summary_cmp>,
             ObjectLess> &SI) {
  if (GSAFOptions::MaxSummary == -1) {
    return;
  }

  const int CARED_INLINE_DEPTH = 10;

  std::map<const GuardedValueFlowNode *, std::set<T *, trace_summary_cmp>,
           ObjectLess>
      TmpSmry[CARED_INLINE_DEPTH + 1];
  int Size[CARED_INLINE_DEPTH + 1] = {0};

  // Partition summaries according to inline depth.
  for (auto &Item : SI) {
    const GuardedValueFlowNode *Key = Item.first;
    for (T *InSmry : Item.second) {
      if (InSmry == nullptr)
        continue;
      unsigned int Depth = InSmry->getInlineDepth();
      if (Depth >= CARED_INLINE_DEPTH) {
        TmpSmry[CARED_INLINE_DEPTH][Key].insert(InSmry);
        Size[CARED_INLINE_DEPTH]++;
      } else {
        TmpSmry[Depth][Key].insert(InSmry);
        Size[Depth]++;
      }
    }
  }

  // Find adaptive inline depth keeping total summary count <= MaxSummary.
  int Sum = 0;
  int Adaptive = 0;
  for (Adaptive = 0; Adaptive < CARED_INLINE_DEPTH + 1; Adaptive++) {
    Sum += Size[Adaptive];
    if (Sum > GSAFOptions::MaxSummary)
      break;
  }

  if (Adaptive < CARED_INLINE_DEPTH + 1) {
    SI.clear();
    for (int I = 0; I < Adaptive; I++) {
      if (Size[I] == 0)
        continue;
      for (auto &Item : TmpSmry[I]) {
        const GuardedValueFlowNode *Key = Item.first;
        for (T *SmryItem : Item.second)
          SI[Key].insert(SmryItem);
      }
    }
  }
}

template <class T, class KeyFn>
void mergeEquivalentSummaries(
    Function *F, SMTRenamingAdvisor *Advisor,
    std::map<const GuardedValueFlowNode *, std::set<T *, trace_summary_cmp>,
             ObjectLess> &SI,
    KeyFn MakeKey) {
  for (auto &Entry : SI) {
    auto &SmrySet = Entry.second;
    if (SmrySet.size() <= 1)
      continue;

    using KeyTy = decltype(MakeKey(*SmrySet.begin()));
    std::map<KeyTy, std::vector<T *>> Groups;
    bool AnyMulti = false;
    for (T *S : SmrySet) {
      if (!S)
        continue;
      auto &Vec = Groups[MakeKey(S)];
      Vec.push_back(S);
      if (Vec.size() > 1)
        AnyMulti = true;
    }
    if (!AnyMulti)
      continue;

    std::set<T *, trace_summary_cmp> NewSet;
    for (auto &GEntry : Groups) {
      auto &Group = GEntry.second;
      if (Group.size() == 1) {
        NewSet.insert(Group.front());
        continue;
      }

      T *Rep = Group.front(); // shortest trace under trace_summary_cmp
      unsigned MinInlineDepth = Rep->getInlineDepth();
      int MergedMask = 0;
      std::unordered_set<const GuardedValueFlowNode *> MergedInputs;
      std::vector<const SummaryBase *> BaseGroup;
      BaseGroup.reserve(Group.size());

      for (T *S : Group) {
        MinInlineDepth = std::min(MinInlineDepth, S->getInlineDepth());
        MergedMask |= S->getVulnerabilityMask();
        const auto &Ins = S->getInputs();
        MergedInputs.insert(Ins.begin(), Ins.end());
        BaseGroup.push_back(S);
      }

      T *Merged = new T(F, Rep->getTrace(), MinInlineDepth);
      Merged->setVulnerabilityMask(MergedMask);
      Merged->setInputs(MergedInputs);
      Merged->mergeDisjunctiveConstraints(BaseGroup, Advisor);

      for (T *S : Group)
        delete S;

      if (!NewSet.insert(Merged).second)
        delete Merged;
    }
    SmrySet = std::move(NewSet);
  }
}

template <typename InsertFn>
void collectMatchingFormalSummaries(
    GSAFChecker *Parent,
    const std::map<const Function *, GSAFSummary *> &FuncSmryMap,
    const GuardedValueFlowCallSite *GraphCS, Function *Callee,
    std::size_t ArgIndex, bool CommonActual,
    std::map<const GuardedValueFlowNode *,
             std::set<InputSummary *, trace_summary_cmp>, ObjectLess>
        GSAFSummary::*MemberMap,
    InsertFn &&OnSummary) {
  assert(Callee);
  if (GraphCS->isBackEdge(Callee))
    return;

  auto It = FuncSmryMap.find(Callee);
  if (It == FuncSmryMap.end())
    return;

  GSAFSummary *AllSmry = It->second;
  assert(AllSmry);
  const auto &TargetMap = AllSmry->*MemberMap;

  auto *CalleeGraph = Parent->getGraph(Callee);
  size_t NumArgument = CommonActual ? CalleeGraph->getNumCommonArgument()
                                    : CalleeGraph->getNumPseudoArgument();
  if (ArgIndex < NumArgument) {
    const GuardedValueFlowNode *Formal =
        CommonActual
            ? static_cast<const GuardedValueFlowNode *>(
                  CalleeGraph->getCommonArgument(ArgIndex))
            : static_cast<const GuardedValueFlowNode *>(
                  CalleeGraph->getPseudoArgument(ArgIndex));
    auto SmryIt = TargetMap.find(Formal);
    if (SmryIt != TargetMap.end()) {
      for (InputSummary *CalleeInSmry : SmryIt->second)
        OnSummary(CalleeInSmry);
    }
    return;
  }

  assert(CommonActual);
  for (size_t AI = 0, AE = CalleeGraph->getNumVarArgument(); AI != AE; ++AI) {
    auto *Formal = CalleeGraph->getVarArgument(AI);
    assert((nodeOfKind<GuardedValueFlowNode::Kind::VariableArgument,
                       GuardedValueFlowNode>(Formal)));
    auto SmryIt = TargetMap.find(Formal);
    if (SmryIt != TargetMap.end()) {
      for (InputSummary *CalleeInSmry : SmryIt->second)
        OnSummary(CalleeInSmry);
    }
  }
}

} // namespace

SummaryInliner::SummaryInliner(FunctionAnalysisContext &Context)
    : Ctx(Context) {}

SummaryInliner::~SummaryInliner() { RenamedSummaryCache.clear(); }

InputSummary *SummaryInliner::createInputSummary(
    const SMTExprVec &Constraints, std::shared_ptr<VulnerabilityTrace> Trace,
    const std::unordered_set<const GuardedValueFlowNode *> *Inputs,
    unsigned InlineDepth) {
  auto *InSmry = new InputSummary(Ctx.F, std::move(Trace), InlineDepth);
  InSmry->setVulnerabilityMask(-1);
  auto NonSymDep = Constraints.toAndExpr();
  InSmry->addNonSymDeps(SummaryCacheItem(&NonSymDep, "", 0));
  if (Inputs)
    InSmry->setInputs(*Inputs);
  return InSmry;
}

OutputSummary *SummaryInliner::createOutputSummary(
    const SMTExprVec &Constraints, std::shared_ptr<VulnerabilityTrace> Trace,
    const std::unordered_set<const GuardedValueFlowNode *> *Inputs,
    unsigned InlineDepth) {
  auto *OutSmry = new OutputSummary(Ctx.F, std::move(Trace), InlineDepth);
  OutSmry->setVulnerabilityMask(-1);
  auto NonSymDep = Constraints.toAndExpr();
  OutSmry->addNonSymDeps(SummaryCacheItem(&NonSymDep, "", 0));
  if (Inputs)
    OutSmry->setInputs(*Inputs);
  return OutSmry;
}

void SummaryInliner::addCachedConstraintsToSummary(SummaryBase *S) {
  for (const SummaryCacheItem &Item : Ctx.NonSymDepsCache.getCacheVector()) {
    if (static_cast<unsigned>(Item.depth) < GSAFOptions::InlineDepth)
      S->addNonSymDeps(Item);
  }

  for (const SummaryCacheItem &Item : Ctx.SymbDepsCache.getCacheVector()) {
    if (static_cast<unsigned>(Item.depth) < GSAFOptions::InlineDepth)
      S->addSymbDeps(Item);
  }
}

void SummaryInliner::finalizeSummary() {
  mergeEquivalentSummaries(
      Ctx.F, &Ctx.Parent->SMTAdvisor, Ctx.Smry->OutSmrys, [](OutputSummary *S) {
        return std::make_pair(S->getSourceNode(), S->getSourceSite());
      });
  mergeEquivalentSummaries(
      Ctx.F, &Ctx.Parent->SMTAdvisor, Ctx.Smry->InSmrys, [](InputSummary *S) {
        return std::make_tuple(S->getSourceNode(), S->getSourceSite(),
                               S->getTailNode(), S->getTailSite());
      });
  mergeEquivalentSummaries(
      Ctx.F, &Ctx.Parent->SMTAdvisor, Ctx.Smry->TaintSourceWrapperSmrys,
      [](InputSummary *S) {
        return std::make_tuple(S->getSourceNode(), S->getSourceSite(),
                               S->getTailNode(), S->getTailSite());
      });
  finalizeSummaryItem(Ctx.Smry->InSmrys);
  finalizeSummaryItem(Ctx.Smry->OutSmrys);
  finalizeSummaryItem(Ctx.Smry->TaintSourceWrapperSmrys);
}

void SummaryInliner::initSummary() {
  auto NativeRange2 = callSites(Ctx.Graph);
  for (auto CSIt = NativeRange2.begin(), CSE = NativeRange2.end(); CSIt != CSE;
       ++CSIt) {
    auto *GraphCS = *CSIt;
    for (auto CalleeIt = GraphCS->getCallees().begin(),
              CalleeEnd = GraphCS->getCallees().end();
         CalleeIt != CalleeEnd; ++CalleeIt) {
      Function *Callee = *CalleeIt;
      auto NativeRange3 = callOutputs(GraphCS, Callee);
      for (auto It = NativeRange3.begin(), E = NativeRange3.end(); It != E;
           ++It) {
        initOutputSummary(GraphCS, Callee, *It);
      }

      for (auto It = GraphCS->input_begin(Callee),
                E = GraphCS->input_end(Callee);
           It != E; ++It) {
        auto &InputStruct = *It;
        initInputSummary(GraphCS, Callee, InputStruct.InputNode,
                         InputStruct.InputIndex, InputStruct.IsCommonInput);
        initSourceWrapperSummary(GraphCS, Callee, InputStruct.InputNode,
                                 InputStruct.InputIndex,
                                 InputStruct.IsCommonInput);
      }
    }
  }
}

void SummaryInliner::initOutputSummary(
    const GuardedValueFlowCallSite *GraphCS, Function *Callee,
    const GuardedValueFlowCallOutputNode *Node) {
  assert(Node && Callee);
  assert((!GraphCS->getCalledFunction() ||
          GraphCS->getCalledFunction() == Callee) &&
         "Direct call has only one callee.");

  if (GraphCS->isBackEdge(Callee))
    return;

  auto It = Ctx.Parent->FuncSmryMap.find(Callee);
  if (It == Ctx.Parent->FuncSmryMap.end())
    return;

  GSAFSummary *AllSmry = It->second;
  assert(AllSmry);

  auto *CalleeGraph = Ctx.Parent->getGraph(Callee);
  if (!CalleeGraph)
    return;
  auto *RetNode =
      nodeOfKind<GuardedValueFlowNode::Kind::CallSiteCommonOutput,
                 GuardedValueFlowCallOutputNode>(Node)
          ? static_cast<const GuardedValueFlowNode *>(
                CalleeGraph->getCommonReturn())
          : static_cast<const GuardedValueFlowNode *>(
                CalleeGraph->getPseudoReturn(Node->getIndex()));
  if (!RetNode)
    return;
  auto SmryIt = AllSmry->OutSmrys.find(RetNode);
  if (SmryIt == AllSmry->OutSmrys.end())
    return;

  for (auto *OutSmry : SmryIt->second) {
    auto *SrcNode = OutSmry->getSourceNode();
    if (!isa<GuardedValueFlowArgumentNode>(SrcNode)) {
      if (OutSmry->getInlineDepth() >= GSAFOptions::InlineDepth)
        continue;
      SourceOutSmryVec.emplace_back(Node, OutSmry);
    } else {
      assert(isa<GuardedValueFlowArgumentNode>(SrcNode));
      if (nodeOfKind<GuardedValueFlowNode::Kind::VariableArgument,
                     GuardedValueFlowNode>(SrcNode)) {
        for (size_t I = 0; I < GraphCS->getCommonInputs().size(); I++) {
          OutputSmryMap[std::make_tuple(GraphCS->getCommonInputs()[I], Node,
                                        Callee)]
              .insert(OutSmry);
        }
      } else if (nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                            GuardedValueFlowNode>(SrcNode)) {
        size_t ArgIdx = SrcNode->getIndex();
        if (ArgIdx < GraphCS->getCommonInputs().size()) {
          OutputSmryMap[std::make_tuple(GraphCS->getCommonInput(ArgIdx), Node,
                                        Callee)]
              .insert(OutSmry);
        }
      } else {
        assert((nodeOfKind<GuardedValueFlowNode::Kind::PseudoArgument,
                           GuardedValueFlowNode>(SrcNode)));
        size_t Index = SrcNode->getIndex();
        if (auto *PseudoInput = GraphCS->getPseudoInput(Callee, Index)) {
          OutputSmryMap[std::make_tuple(PseudoInput, Node, Callee)].insert(
              OutSmry);
        }
      }
    }
  }
}

void SummaryInliner::initInputSummary(const GuardedValueFlowCallSite *GraphCS,
                                      Function *Callee,
                                      const GuardedValueFlowNode *ActualArg,
                                      std::size_t ArgIndex, bool CommonActual) {
  assert(ActualArg);
  collectMatchingFormalSummaries(
      Ctx.Parent, Ctx.Parent->FuncSmryMap, GraphCS, Callee, ArgIndex,
      CommonActual, &GSAFSummary::InSmrys,
      [&](InputSummary *CalleeInSmry) {
        InputSmryMap[std::make_pair(ActualArg, GraphCS)].insert(CalleeInSmry);
      });
}

void SummaryInliner::initSourceWrapperSummary(
    const GuardedValueFlowCallSite *GraphCS, Function *Callee,
    const GuardedValueFlowNode *ActualArg, std::size_t ArgIndex,
    bool CommonActual) {
  assert(ActualArg);
  collectMatchingFormalSummaries(
      Ctx.Parent, Ctx.Parent->FuncSmryMap, GraphCS, Callee, ArgIndex,
      CommonActual, &GSAFSummary::TaintSourceWrapperSmrys,
      [&](InputSummary *CalleeInSmry) {
        SourceWrapperSmryMap[GraphCS][ActualArg].insert(CalleeInSmry);
      });
}

bool SummaryInliner::matchFormalActual(SummaryBase *Smry,
                                       const GuardedValueFlowCallSite *GraphCS,
                                       const std::string &RenameSuffix) {
  bool OnlyFreshEqualities = !Ctx.UsedRenamingCallSites.contains(GraphCS);
  Ctx.UsedRenamingCallSites.add(GraphCS);

  auto *CalleeGraph = Ctx.Parent->getGraph(Smry->getFunction());
  for (auto *Formal : Smry->getInputs()) {
    const std::string &FormalDesc = detail::encodingSymbol(Formal);
    SMTExpr FormalExpr = Ctx.Solver->getSMTFactory().createBitVecConst(
        FormalDesc + RenameSuffix,
        detail::encodingTypeSize(Ctx.Parent->getModule()->getDataLayout(),
                                 Formal->getType()));
    if (nodeOfKind<GuardedValueFlowNode::Kind::VariableArgument,
                   GuardedValueFlowNode>(Formal)) {
      OnlyFreshEqualities = false;
      unsigned VarActualArgStart = CalleeGraph->getNumCommonArgument();
      unsigned VarActualArgEnd = GraphCS->getCommonInputs().size();
      if (VarActualArgStart < VarActualArgEnd) {
        SMTExpr Mapping = Ctx.Solver->getSMTFactory().createEmptySMTExpr();
        bool HasMapping = false;
        for (unsigned Idx = VarActualArgStart; Idx < VarActualArgEnd; Idx++) {
          auto *ActualNode = GraphCS->getCommonInputs()[Idx];
          if (!ActualNode)
            continue;
          SMTExpr ActualExpr = Ctx.Solver->getOrInsertExpr(ActualNode);
          if (!ActualExpr.isBitVector() ||
              ActualExpr.getBitVecSize() != FormalExpr.getBitVecSize()) {
            continue;
          }
          SMTExpr Eq = (FormalExpr == ActualExpr);
          Mapping = HasMapping ? (Mapping || Eq) : Eq;
          HasMapping = true;

          Ctx.Solver->addAll(Ctx.Solver->getDataDeps(ActualNode));
        }
        if (HasMapping)
          Ctx.Solver->add(Mapping);
      }
    } else {
      const GuardedValueFlowNode *ActualNode = nullptr;
      if (nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                     GuardedValueFlowNode>(Formal)) {
        if (Formal->getIndex() < GraphCS->getCommonInputs().size())
          ActualNode = GraphCS->getCommonInput(Formal->getIndex());
      } else {
        ActualNode =
            GraphCS->getPseudoInput(Smry->getFunction(), Formal->getIndex());
      }
      if (!ActualNode)
        continue;

      SMTExpr ActualExpr = Ctx.Solver->getOrInsertExpr(ActualNode);
      if (FormalExpr.getBitVecSize() != ActualExpr.getBitVecSize())
        continue;
      SMTExpr Mapping = (FormalExpr == ActualExpr);
      Ctx.Solver->add(Mapping);

      auto ActualDeps = Ctx.Solver->getDataDeps(ActualNode);
      if (!ActualDeps.empty())
        OnlyFreshEqualities = false;
      Ctx.Solver->addAll(ActualDeps);
    }
  }
  return OnlyFreshEqualities;
}

bool SummaryInliner::hasSummary(const GuardedValueFlowCallSite *GraphCS,
                                const GuardedValueFlowNode *Node,
                                bool IsCommonArgSrc) const {
  assert(GraphCS);
  Function *Callee = GraphCS->getCalledFunction();
  if (Callee == Ctx.F)
    return false;

  auto SrcIt = Ctx.Sources.find(GraphCS);
  if (SrcIt != Ctx.Sources.end() &&
      SrcIt->second.count(dyn_cast<GuardedValueFlowNode>(Node))) {
    return true;
  }

  if (!IsCommonArgSrc || Ctx.CommonArgCanInlineInputSmry) {
    auto InSmryIt = InputSmryMap.find(std::make_pair(Node, GraphCS));
    if (InSmryIt != InputSmryMap.end() && !InSmryIt->second.empty())
      return true;
  }

  auto SourceWrapperIt = SourceWrapperSmryMap.find(GraphCS);
  if (SourceWrapperIt != SourceWrapperSmryMap.end()) {
    auto SmrySetIt = SourceWrapperIt->second.find(Node);
    if (SmrySetIt != SourceWrapperIt->second.end())
      return !SmrySetIt->second.empty();
  }

  const auto &ReachSet = IsCommonArgSrc ? Ctx.CanReachCommonArgSite
                                        : Ctx.CanReachAnyRelevantSite;
  for (auto CalleeIt = GraphCS->getCallees().begin(),
            CalleeEnd = GraphCS->getCallees().end();
       CalleeIt != CalleeEnd; ++CalleeIt) {
    Function *Callee = *CalleeIt;
    auto NativeRange4 = callOutputs(GraphCS, Callee);
    for (auto It = NativeRange4.begin(), E = NativeRange4.end(); It != E;
         ++It) {
      if (Ctx.RelevantNodesBuilt && !ReachSet.count(*It))
        continue;
      auto OutSmryIt = OutputSmryMap.find(std::make_tuple(Node, *It, Callee));
      if (OutSmryIt != OutputSmryMap.end() && !OutSmryIt->second.empty())
        return true;
    }
  }

  return false;
}

bool SummaryInliner::inlineReturnSymbolicSummary(
    const GuardedValueFlowCallOutputNode *Node) {
  if (!GSAFOptions::EnableCSSymSummary)
    return false;

  assert(Node);
  assert(Node->getGraph() == Ctx.Graph);

  if (Ctx.CallSiteOutputCache.contains(Node))
    return false;

  const GuardedValueFlowCallSite *CS = callSite(Node);
  assert(CS);
  int CSIdx = -1;
  if (nodeOfKind<GuardedValueFlowNode::Kind::CallSitePseudoOutput,
                 GuardedValueFlowCallOutputNode>(Node)) {
    CSIdx = Node->getIndex();
  }

  Function *Callee = CS->getCalledFunction();
  if (!Callee || Callee == Ctx.F || Callee->empty())
    return false;

  if (CS->isBackEdge(Callee))
    return false;

  auto *CalleeGraph = Ctx.Parent->getGraph(Callee);
  if (!CalleeGraph)
    return false;
  const GuardedValueFlowReturnNode *RetNodeInCallee =
      CSIdx >= 0 ? CalleeGraph->getPseudoReturn(CSIdx)
                 : CalleeGraph->getCommonReturn();
  if (!RetNodeInCallee)
    return false;

  auto It = Ctx.Parent->FuncSmryMap.find(Callee);
  if (It == Ctx.Parent->FuncSmryMap.end() || !It->second)
    return false;
  GSAFSummary *AllSmry = It->second;
  auto SymSmryPair = AllSmry->RetSmrys.find(RetNodeInCallee);
  if (SymSmryPair == AllSmry->RetSmrys.end())
    return false;

  std::string RenamingSuffix = format_str("_CS%p", CS->getInstruction());

  for (const SummaryCacheItem &Item :
       SymSmryPair->second->getNonSymDepsCache()) {
    Ctx.SymbDepsCache.push_back(SummaryCacheItem(
        Item.constraints, Item.suffix + RenamingSuffix, Item.depth + 1));
  }
  for (const SummaryCacheItem &Item : SymSmryPair->second->getSymbDepsCache()) {
    Ctx.SymbDepsCache.push_back(SummaryCacheItem(
        Item.constraints, Item.suffix + RenamingSuffix, Item.depth + 1));
  }

  matchFormalActual(SymSmryPair->second, CS, RenamingSuffix);

  SMTExpr FormalRetExpr = Ctx.Solver->getSMTFactory().createBitVecConst(
      detail::encodingSymbol(SymSmryPair->first) + RenamingSuffix,
      detail::encodingTypeSize(Ctx.Parent->getModule()->getDataLayout(),
                               SymSmryPair->first->getType()));
  SMTExpr NodeExpr = Ctx.Solver->getOrInsertExpr(Node);

  if (!FormalRetExpr.isBitVector() || !NodeExpr.isBitVector() ||
      FormalRetExpr.getBitVecSize() != NodeExpr.getBitVecSize())
    return false;

  Ctx.CallSiteOutputCache.add(Node);
  Ctx.Solver->add(FormalRetExpr == NodeExpr);
  return true;
}

bool SummaryInliner::inlineReturnSymbolicSummary(
    Vulnerability::ValueSitePairType Src) {
  if (!GSAFOptions::EnableCSSymSummary)
    return false;

  const GuardedValueFlowCallOutputNode *CurrentSrcSiteOutput = nullptr;
  if (Src.second) {
    if (auto *SrcSite = dyn_cast<GuardedValueFlowCallSite>(Src.second)) {
      CurrentSrcSiteOutput = dyn_cast_or_null<GuardedValueFlowCallOutputNode>(
          SrcSite->getCommonOutput());
    }
  }

  bool Inlined = false;
  unsigned NumToInline = GSAFOptions::InlineCSSymDepth;
  unsigned NumInlined = 0;

  if (NumInlined == NumToInline)
    return false;

  std::list<const GuardedValueFlowCallOutputNode *> CommonCSOCache;
  std::list<const GuardedValueFlowCallOutputNode *> PseudoCSOCache;

  using RangeTy = std::pair<
      std::vector<const GuardedValueFlowCallOutputNode *>::iterator,
      std::vector<const GuardedValueFlowCallOutputNode *>::iterator>;
  auto doInitialization = [&CommonCSOCache, &PseudoCSOCache,
                           CurrentSrcSiteOutput, this](RangeTy Range) {
    CommonCSOCache.clear();
    PseudoCSOCache.clear();

    for (auto &It = Range.first; It != Range.second; ++It) {
      auto *CSO = *It;
      if (Function *CSOFunc = callSite(CSO)->getCalledFunction()) {
        if (CSOFunc->empty())
          continue;
      }

      if (nodeOfKind<GuardedValueFlowNode::Kind::CallSiteCommonOutput,
                     GuardedValueFlowCallOutputNode>(CSO)) {
        if (Ctx.Sources.count(callSite(CSO)) ||
            SourceWrapperSmryMap.count(callSite(CSO))) {
          if (!CommonCSOCache.empty() &&
              CommonCSOCache.front() == CurrentSrcSiteOutput) {
            auto PosIt = CommonCSOCache.begin();
            ++PosIt;
            CommonCSOCache.insert(PosIt, CSO);
          } else {
            CommonCSOCache.push_front(CSO);
          }
        } else {
          CommonCSOCache.push_back(CSO);
        }
      } else {
        PseudoCSOCache.push_back(CSO);
      }
    }
  };

  auto doInline =
      [this, &Inlined, &NumToInline, &NumInlined](
          std::list<const GuardedValueFlowCallOutputNode *> &CSOCache) {
        for (auto *CSO : CSOCache) {
          if (inlineReturnSymbolicSummary(CSO)) {
            NumInlined++;
            if (!Inlined)
              Inlined = true;
            if (NumInlined == NumToInline)
              break;
          }
        }
      };

  doInitialization(Ctx.Solver->getUsedCallSiteOutputs(false));

  while (!CommonCSOCache.empty() || !PseudoCSOCache.empty()) {
    doInline(CommonCSOCache);
    if (NumInlined == NumToInline)
      break;

    doInline(PseudoCSOCache);
    if (NumInlined == NumToInline)
      break;

    doInitialization(Ctx.Solver->getUsedCallSiteOutputs(false));
  }

  if (NumInlined == NumToInline)
    Ctx.Solver->getUsedCallSiteOutputs(false);

  return Inlined;
}

void SummaryInliner::buildReturnSymbolicSummary() {
  if (!GSAFOptions::EnableCSSymSummary ||
      !Ctx.Parent->hasNonBackEdgeCaller(Ctx.F)) {
    return;
  }

  if (Ctx.Graph->return_begin() == Ctx.Graph->return_end())
    return;

  if (Ctx.Solver) {
    Ctx.Solver->reset();
  } else {
    Ctx.ensureSolver();
  }
  Ctx.resetState();

  for (auto It = Ctx.Graph->return_begin(), E = Ctx.Graph->return_end();
       It != E; ++It) {
    Ctx.TimeChecker->check();

    const GuardedValueFlowReturnNode *Ret = *It;
    assert(Ret);

    Ctx.pushState();
    Ctx.Solver->push();
    Ctx.Solver->addAll(Ctx.Solver->getDataDeps(Ret));

    inlineReturnSymbolicSummary({nullptr, nullptr});

    auto *SymSmry = new SymbolicSummary(Ctx.F, GSAFOptions::InlineDepth);
    addCachedConstraintsToSummary(SymSmry);

    Ctx.Smry->RetSmrys.insert(std::make_pair(Ret, SymSmry));
    auto NonSymDep = Ctx.Solver->assertions().toAndExpr();
    SymSmry->addNonSymDeps(SummaryCacheItem(&NonSymDep, "", 0));
    SymSmry->setInputs(Ctx.Solver->getUsedFunctionArguments());
    Ctx.Solver->pop();
    Ctx.popState();
  }
}

SMTExpr
SummaryInliner::getTranslatedRenamedSummary(const SummaryCacheItem &Item) {
  Z3_ast SummaryAst = nullptr;
  bool IsLiteralTrue = false;
  bool IsLiteralFalse = false;
  {
    SummaryBase::SMTReadLock();
    SummaryAst = static_cast<Z3_ast>(Item.constraints->getZ3Expr());
    if (Item.constraints->isApp()) {
      IsLiteralTrue = Item.constraints->isTrue();
      IsLiteralFalse = Item.constraints->isFalse();
    }
    SummaryBase::SMTReadUnlock();
  }
  if (IsLiteralTrue)
    return Ctx.Fctry->createBoolVal(true);
  if (IsLiteralFalse)
    return Ctx.Fctry->createBoolVal(false);

  RenamedSummaryKey Key{SummaryAst, Item.suffix};
  auto It = RenamedSummaryCache.find(Key);
  if (It != RenamedSummaryCache.end())
    return It->second;

  SummaryBase::SMTReadLock();
  SMTExpr Translated = Ctx.Fctry->translate(*Item.constraints);
  SummaryBase::SMTReadUnlock();

  SMTExprVec TempVec = Ctx.Fctry->createEmptySMTExprVec();
  TempVec.push_back(Translated);
  std::unordered_map<std::string, SMTExpr> Mapping;
  SMTExpr Renamed =
      Ctx.Fctry
          ->rename(TempVec, Item.suffix, Mapping, &Ctx.Parent->SMTAdvisor)
          .first.toAndExpr();
  auto Inserted = RenamedSummaryCache.emplace(std::move(Key), Renamed);
  return Inserted.first->second;
}

bool SummaryInliner::summarizeArgumentDAG(const GuardedValueFlowNode *ArgNode) {
  const bool IsCommonArgSrc =
      nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                 GuardedValueFlowNode>(ArgNode) != nullptr;
  const auto &ReachSet = IsCommonArgSrc ? Ctx.CanReachCommonArgSite
                                        : Ctx.CanReachAnyRelevantSite;
  const auto Src =
      std::make_pair(ArgNode, static_cast<const GuardedValueFlowSite *>(nullptr));

  struct DagEdge {
    size_t From = 0;
    size_t To = 0;
    const GuardedValueFlowCallSite *CS = nullptr;
    OutputSummary *OutSmry = nullptr;
  };
  enum TargetKind {
    TK_Return,
    TK_Sink,
    TK_CallInput,
    TK_SourceWrapper,
    TK_DirectSource,
  };
  struct DagTarget {
    TargetKind Kind;
    size_t NodeIdx;
    const GuardedValueFlowSite *Site;
    InputSummary *CalleeInSmry = nullptr;
  };

  std::vector<const GuardedValueFlowNode *> Nodes;
  std::unordered_map<const GuardedValueFlowNode *, size_t> NodeId;
  std::vector<DagEdge> Edges;
  std::set<std::tuple<size_t, size_t, const GuardedValueFlowCallSite *,
                      OutputSummary *>>
      SeenEdges;
  std::vector<DagTarget> Targets;
  std::set<std::tuple<int, size_t, const GuardedValueFlowSite *, InputSummary *>>
      SeenTargets;

  auto getOrAddNode = [&](const GuardedValueFlowNode *N) -> size_t {
    auto It = NodeId.find(N);
    if (It != NodeId.end())
      return It->second;
    size_t Id = Nodes.size();
    Nodes.push_back(N);
    NodeId.emplace(N, Id);
    return Id;
  };

  auto addEdge = [&](size_t From, size_t To, const GuardedValueFlowCallSite *CS,
                     OutputSummary *OutSmry) {
    if (SeenEdges.emplace(From, To, CS, OutSmry).second)
      Edges.push_back(DagEdge{From, To, CS, OutSmry});
  };

  auto addTarget = [&](TargetKind Kind, size_t NIdx,
                       const GuardedValueFlowSite *Site,
                       InputSummary *InSmry = nullptr) {
    if (SeenTargets.emplace(static_cast<int>(Kind), NIdx, Site, InSmry).second)
      Targets.push_back(DagTarget{Kind, NIdx, Site, InSmry});
  };

  auto TaintV = Ctx.asTaintStyle();
  const bool IsSinkFunc =
      TaintV && TaintV->isSinkFunction(
                    Ctx.Graph, dyn_cast<GuardedValueFlowArgumentNode>(ArgNode));

  getOrAddNode(ArgNode);
  for (size_t QueueIdx = 0; QueueIdx < Nodes.size(); ++QueueIdx) {
    const GuardedValueFlowNode *U = Nodes[QueueIdx];
    Ctx.TraceBuilder.push();
    if (Ctx.TraceBuilder.recentObj() != U)
      Ctx.TraceBuilder.add(U);

    for (const GuardedValueFlowSite *UseSite : U->useSites()) {
      if (!UseSite)
        continue;
      if (const auto *RN = dyn_cast<GuardedValueFlowReturnNode>(U)) {
        bool MatchesAnyIncoming = std::any_of(
            RN->incomingReturns().begin(), RN->incomingReturns().end(),
            [&](const GuardedValueFlowReturnNode::ReturnIncoming &Inc) {
              return Inc.site == UseSite;
            });
        if (!MatchesAnyIncoming)
          continue;
      }

      auto UTy = Ctx.Vuln->checkSite(UseSite, Ctx.TraceBuilder);
      if (UTy == Vulnerability::ST_Others)
        continue;
      if (UTy == Vulnerability::ST_Call &&
          !hasSummary(dyn_cast<GuardedValueFlowCallSite>(UseSite), U,
                      IsCommonArgSrc)) {
        continue;
      }

      if (UTy & Vulnerability::ST_Return)
        addTarget(TK_Return, QueueIdx, UseSite);
      if (UTy & Vulnerability::ST_Sink)
        addTarget(TK_Sink, QueueIdx, UseSite);
      if (UTy & Vulnerability::ST_Call) {
        const auto *GraphCS = cast<GuardedValueFlowCallSite>(UseSite);
        if (!IsSinkFunc) {
          auto InIt = InputSmryMap.find(std::make_pair(U, GraphCS));
          if (InIt != InputSmryMap.end()) {
            for (InputSummary *InSmry : InIt->second) {
              if (InSmry->getInlineDepth() < GSAFOptions::InlineDepth)
                addTarget(TK_CallInput, QueueIdx, GraphCS, InSmry);
            }
          }
        }
        if (Ctx.isTaintStyle()) {
          auto SWIt = SourceWrapperSmryMap.find(GraphCS);
          if (SWIt != SourceWrapperSmryMap.end()) {
            auto NodeIt = SWIt->second.find(U);
            if (NodeIt != SWIt->second.end()) {
              for (InputSummary *WrapSmry : NodeIt->second) {
                if (WrapSmry->getInlineDepth() < GSAFOptions::InlineDepth)
                  addTarget(TK_SourceWrapper, QueueIdx, GraphCS, WrapSmry);
              }
            }
          }
          auto SrcIt = Ctx.Sources.find(GraphCS);
          if (SrcIt != Ctx.Sources.end() && SrcIt->second.count(U))
            addTarget(TK_DirectSource, QueueIdx, GraphCS);
        }

        for (Function *Callee : GraphCS->getCallees()) {
          for (const GuardedValueFlowCallOutputNode *OutputNode :
               callOutputs(GraphCS, Callee)) {
            if (Ctx.RelevantNodesBuilt && !ReachSet.count(OutputNode))
              continue;
            auto OutIt =
                OutputSmryMap.find(std::make_tuple(U, OutputNode, Callee));
            if (OutIt == OutputSmryMap.end())
              continue;
            for (OutputSummary *OutSmry : OutIt->second) {
              if (OutSmry->getInlineDepth() >= GSAFOptions::InlineDepth)
                continue;
              if (Ctx.Vuln->checkNode(OutputNode, Ctx.TraceBuilder))
                continue;
              size_t ToIdx = getOrAddNode(OutputNode);
              addEdge(QueueIdx, ToIdx, GraphCS, OutSmry);
            }
          }
        }
      }
    }

    auto FlowParents = valueFlowParents(U, GSAFOptions::EnableArithmeticFlow);
    for (const GuardedValueFlowNode *P : FlowParents) {
      if (!P)
        continue;
      if (Ctx.RelevantNodesBuilt && !ReachSet.count(P))
        continue;
      if (Ctx.Vuln->checkNode(P, Ctx.TraceBuilder))
        continue;
      size_t ToIdx = getOrAddNode(P);
      addEdge(QueueIdx, ToIdx, nullptr, nullptr);
    }

    Ctx.TraceBuilder.pop();
  }

  if (Targets.empty())
    return true;

  auto computeSCC = [](size_t N, const std::vector<std::vector<size_t>> &Adj,
                       std::vector<size_t> &SccId,
                       std::vector<size_t> &SccSizes) {
    SccId.assign(N, static_cast<size_t>(-1));
    SccSizes.clear();
    std::vector<size_t> Disc(N, 0), Low(N, 0), Stack;
    std::vector<bool> OnStack(N, false);
    size_t TimerVal = 0;

    struct Frame {
      size_t U;
      size_t NextEdge;
    };
    std::vector<Frame> CallStack;
    for (size_t Start = 0; Start < N; ++Start) {
      if (Disc[Start] != 0)
        continue;
      Disc[Start] = Low[Start] = ++TimerVal;
      Stack.push_back(Start);
      OnStack[Start] = true;
      CallStack.push_back({Start, 0});

      while (!CallStack.empty()) {
        auto &Top = CallStack.back();
        size_t U = Top.U;
        if (Top.NextEdge < Adj[U].size()) {
          size_t V = Adj[U][Top.NextEdge++];
          if (Disc[V] == 0) {
            Disc[V] = Low[V] = ++TimerVal;
            Stack.push_back(V);
            OnStack[V] = true;
            CallStack.push_back({V, 0});
          } else if (OnStack[V]) {
            Low[U] = std::min(Low[U], Disc[V]);
          }
        } else {
          if (Low[U] == Disc[U]) {
            size_t Id = SccSizes.size();
            size_t Count = 0;
            while (true) {
              size_t W = Stack.back();
              Stack.pop_back();
              OnStack[W] = false;
              SccId[W] = Id;
              ++Count;
              if (W == U)
                break;
            }
            SccSizes.push_back(Count);
          }
          CallStack.pop_back();
          if (!CallStack.empty()) {
            size_t Parent = CallStack.back().U;
            Low[Parent] = std::min(Low[Parent], Low[U]);
          }
        }
      }
    }
  };

  // Trigger structurally when the argument's reachable graph has a cycle or
  // > 64 distinct paths (where path-by-path DFS explodes exponentially).
  std::vector<std::vector<size_t>> FullAdj(Nodes.size());
  bool HasSelfLoop = false;
  for (const auto &E : Edges) {
    FullAdj[E.From].push_back(E.To);
    if (E.From == E.To)
      HasSelfLoop = true;
  }
  std::vector<size_t> FullSccId, FullSccSizes;
  computeSCC(Nodes.size(), FullAdj, FullSccId, FullSccSizes);
  bool HasCycle = HasSelfLoop;
  for (size_t Sz : FullSccSizes) {
    if (Sz > 1) {
      HasCycle = true;
      break;
    }
  }
  if (!HasCycle) {
    std::vector<std::vector<size_t>> SccNodes(FullSccSizes.size());
    for (size_t I = 0; I < Nodes.size(); ++I)
      SccNodes[FullSccId[I]].push_back(I);
    std::vector<uint64_t> PathCount(Nodes.size(), 0);
    PathCount[0] = 1;
    for (size_t S = SccNodes.size(); S-- > 0;) {
      for (size_t U : SccNodes[S]) {
        if (PathCount[U] == 0)
          continue;
        for (size_t V : FullAdj[U])
          PathCount[V] = std::min<uint64_t>(1000, PathCount[V] + PathCount[U]);
      }
    }
    uint64_t TotalPaths = 0;
    for (const auto &T : Targets)
      TotalPaths = std::min<uint64_t>(1000, TotalPaths + PathCount[T.NodeIdx]);
    if (TotalPaths <= 64)
      return false;
  }

  std::vector<std::vector<size_t>> InEdges(Nodes.size());
  for (size_t EIdx = 0; EIdx < Edges.size(); ++EIdx)
    InEdges[Edges[EIdx].To].push_back(EIdx);

  auto appendFormalActualEqs = [&](SummaryBase *CalleeSmry,
                                   const GuardedValueFlowCallSite *GraphCS,
                                   const std::string &RenameSuffix,
                                   SMTExprVec &DestEqs) {
    auto *CalleeGraph = Ctx.Parent->getGraph(CalleeSmry->getFunction());
    if (!CalleeGraph)
      return;
    for (auto *Formal : CalleeSmry->getInputs()) {
      const std::string &FormalDesc = detail::encodingSymbol(Formal);
      SMTExpr FormalExpr = Ctx.Fctry->createBitVecConst(
          FormalDesc + RenameSuffix,
          detail::encodingTypeSize(Ctx.Parent->getModule()->getDataLayout(),
                                   Formal->getType()));
      if (nodeOfKind<GuardedValueFlowNode::Kind::VariableArgument,
                     GuardedValueFlowNode>(Formal)) {
        unsigned VarStart = CalleeGraph->getNumCommonArgument();
        unsigned VarEnd = GraphCS->getCommonInputs().size();
        if (VarStart < VarEnd) {
          SMTExpr Mapping = Ctx.Fctry->createEmptySMTExpr();
          bool HasMapping = false;
          for (unsigned Idx = VarStart; Idx < VarEnd; ++Idx) {
            auto *ActualNode = GraphCS->getCommonInputs()[Idx];
            if (!ActualNode)
              continue;
            SMTExpr ActualExpr = Ctx.Solver->getOrInsertExpr(ActualNode);
            if (!ActualExpr.isBitVector() ||
                ActualExpr.getBitVecSize() != FormalExpr.getBitVecSize())
              continue;
            SMTExpr Eq = (FormalExpr == ActualExpr);
            Mapping = HasMapping ? (Mapping || Eq) : Eq;
            HasMapping = true;
            Ctx.Solver->addAll(Ctx.Solver->getDataDeps(ActualNode));
          }
          if (HasMapping)
            DestEqs.push_back(Mapping);
        }
      } else {
        const GuardedValueFlowNode *ActualNode = nullptr;
        if (nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                       GuardedValueFlowNode>(Formal)) {
          if (Formal->getIndex() < GraphCS->getCommonInputs().size())
            ActualNode = GraphCS->getCommonInput(Formal->getIndex());
        } else {
          ActualNode = GraphCS->getPseudoInput(CalleeSmry->getFunction(),
                                               Formal->getIndex());
        }
        if (!ActualNode)
          continue;
        SMTExpr ActualExpr = Ctx.Solver->getOrInsertExpr(ActualNode);
        if (FormalExpr.getBitVecSize() != ActualExpr.getBitVecSize())
          continue;
        DestEqs.push_back(FormalExpr == ActualExpr);
        Ctx.Solver->addAll(Ctx.Solver->getDataDeps(ActualNode));
      }
    }
  };

  for (const auto &T : Targets) {
    Ctx.TimeChecker->check();
    const GuardedValueFlowNode *TargetNode = Nodes[T.NodeIdx];
    const auto *TargetRetNode =
        (T.Kind == TK_Return)
            ? dyn_cast<GuardedValueFlowReturnNode>(TargetNode)
            : nullptr;

    auto edgeAllowedIntoTarget = [&](size_t EIdx) -> bool {
      const auto &E = Edges[EIdx];
      if (E.To != T.NodeIdx || !TargetRetNode)
        return true;
      if (E.CS != nullptr)
        return false;
      const GuardedValueFlowNode *FromNode = Nodes[E.From];
      return std::any_of(
          TargetRetNode->incomingReturns().begin(),
          TargetRetNode->incomingReturns().end(),
          [&](const GuardedValueFlowReturnNode::ReturnIncoming &Inc) {
            return Inc.value == FromNode && Inc.site == T.Site;
          });
    };

    // Backward BFS from T.NodeIdx to keep only nodes/edges on ArgNode -> T.
    std::vector<bool> CanReachTarget(Nodes.size(), false);
    std::vector<size_t> Work;
    CanReachTarget[T.NodeIdx] = true;
    Work.push_back(T.NodeIdx);
    while (!Work.empty()) {
      size_t Cur = Work.back();
      Work.pop_back();
      for (size_t EIdx : InEdges[Cur]) {
        if (!edgeAllowedIntoTarget(EIdx))
          continue;
        size_t Pred = Edges[EIdx].From;
        if (!CanReachTarget[Pred]) {
          CanReachTarget[Pred] = true;
          Work.push_back(Pred);
        }
      }
    }
    if (!CanReachTarget[0])
      continue;

    std::vector<size_t> RelNodes;
    std::vector<size_t> GlobalToLocal(Nodes.size(), static_cast<size_t>(-1));
    for (size_t I = 0; I < Nodes.size(); ++I) {
      if (CanReachTarget[I]) {
        GlobalToLocal[I] = RelNodes.size();
        RelNodes.push_back(I);
      }
    }
    const size_t LocalArg = GlobalToLocal[0];
    const size_t LocalTarget = GlobalToLocal[T.NodeIdx];

    std::vector<size_t> RelEdgeGlobal;
    std::vector<std::vector<size_t>> RelAdj(RelNodes.size());
    std::vector<std::vector<size_t>> RelInEdges(RelNodes.size());
    for (size_t EIdx = 0; EIdx < Edges.size(); ++EIdx) {
      const auto &E = Edges[EIdx];
      if (!CanReachTarget[E.From] || !CanReachTarget[E.To])
        continue;
      if (E.From == E.To)
        continue;
      if (!edgeAllowedIntoTarget(EIdx))
        continue;
      size_t LU = GlobalToLocal[E.From];
      size_t LV = GlobalToLocal[E.To];
      size_t LocalEIdx = RelEdgeGlobal.size();
      RelEdgeGlobal.push_back(EIdx);
      RelAdj[LU].push_back(LV);
      RelInEdges[LV].push_back(LocalEIdx);
    }

    std::vector<size_t> LocalSccId, LocalSccSizes;
    computeSCC(RelNodes.size(), RelAdj, LocalSccId, LocalSccSizes);
    size_t MaxSccSize = 1;
    for (size_t Sz : LocalSccSizes)
      MaxSccSize = std::max(MaxSccSize, Sz);
    unsigned RankBits = 2;
    while ((1ULL << RankBits) <= MaxSccSize)
      ++RankBits;

    Ctx.Solver->push();
    Ctx.pushState();
    const unsigned Tag = ++DagEncodeCounter;

    // Ensure ArgNode's expression is registered in UsedFunctionArguments.
    (void)Ctx.Solver->getOrInsertExpr(ArgNode);

    std::vector<SMTExpr> ReachExpr;
    std::vector<SMTExpr> RankExpr;
    ReachExpr.reserve(RelNodes.size());
    RankExpr.reserve(RelNodes.size());
    for (size_t LI = 0; LI < RelNodes.size(); ++LI) {
      if (LI == LocalArg) {
        ReachExpr.push_back(Ctx.Fctry->createBoolVal(true));
      } else {
        ReachExpr.push_back(Ctx.Fctry->createBoolConst(
            "dag_r_" + std::to_string(Tag) + "_" + std::to_string(LI)));
      }
      if (LocalSccSizes[LocalSccId[LI]] > 1) {
        RankExpr.push_back(Ctx.Fctry->createBitVecConst(
            "dag_k_" + std::to_string(Tag) + "_" + std::to_string(LI),
            RankBits));
      } else {
        RankExpr.push_back(Ctx.Fctry->createEmptySMTExpr());
      }
    }

    std::vector<SMTExpr> EdgeBranchExpr(RelEdgeGlobal.size(),
                                        Ctx.Fctry->createBoolVal(false));

    for (size_t LV = 0; LV < RelNodes.size(); ++LV) {
      if (LV == LocalArg)
        continue;
      const GuardedValueFlowNode *V = Nodes[RelNodes[LV]];
      SMTExprVec InDisj = Ctx.Fctry->createEmptySMTExprVec();

      for (size_t LocalEIdx : RelInEdges[LV]) {
        const auto &E = Edges[RelEdgeGlobal[LocalEIdx]];
        size_t LU = GlobalToLocal[E.From];
        const GuardedValueFlowNode *U = Nodes[E.From];

        SMTExprVec EdgeConj = Ctx.Fctry->createEmptySMTExprVec();
        if (!E.CS) {
          auto Pair = Ctx.Solver->getDepsPair(V, U);
          const bool IsSelect =
              isa<GuardedValueFlowOpcodeNode>(V) &&
              cast<GuardedValueFlowOpcodeNode>(V)->getOpcodeKind() ==
                  GuardedValueFlowOpcodeNode::OpcodeKind::Select;
          const bool HasEdgeEq =
              IsSelect || (!isa<GuardedValueFlowOpcodeNode>(V) &&
                           V->getKind() != GuardedValueFlowNode::Kind::Unknown);

          Z3_ast EdgeEqAst = nullptr;
          if (HasEdgeEq) {
            SMTExpr EdgeEq =
                alignAndEqualExpr(*Ctx.Fctry, Ctx.Solver->getOrInsertExpr(V),
                                  Ctx.Solver->getOrInsertExpr(U));
            EdgeEqAst = static_cast<Z3_ast>(EdgeEq.getZ3Expr());
            EdgeConj.push_back(EdgeEq);
          }
          for (unsigned I = 0; I < Pair.first.size(); ++I)
            EdgeConj.push_back(Pair.first[I]);
          for (unsigned I = 0; I < Pair.second.size(); ++I) {
            SMTExpr D = Pair.second[I];
            if (HasEdgeEq && static_cast<Z3_ast>(D.getZ3Expr()) == EdgeEqAst)
              continue;
            Ctx.Solver->add(D);
          }
          if (TargetRetNode && LV == LocalTarget &&
              U->getParentBasicBlock() != T.Site->getParentBasicBlock()) {
            auto RetDeps = ctrlDepsPair(*Ctx.Solver,
                                        T.Site->getParentBasicBlock(),
                                        Ctx.Graph, U->getParentBasicBlock());
            for (unsigned I = 0; I < RetDeps.first.size(); ++I)
              EdgeConj.push_back(RetDeps.first[I]);
            Ctx.Solver->addAll(RetDeps.second);
          }
        } else {
          const auto *CSO = cast<GuardedValueFlowCallOutputNode>(V);
          if (E.CS->getParentBasicBlock() != U->getParentBasicBlock()) {
            auto Deps = ctrlDepsPair(*Ctx.Solver, E.CS->getParentBasicBlock(),
                                     Ctx.Graph, U->getParentBasicBlock());
            for (unsigned I = 0; I < Deps.first.size(); ++I)
              EdgeConj.push_back(Deps.first[I]);
            Ctx.Solver->addAll(Deps.second);
          }
          Ctx.TraceBuilder.push();
          if (Ctx.TraceBuilder.recentObj() != U)
            Ctx.TraceBuilder.add(U);
          SMTExprVec CallPrereq = Ctx.Fctry->createEmptySMTExprVec();
          Ctx.Vuln->setPrerequisites(Ctx.Solver, E.CS, Ctx.TraceBuilder,
                                     CallPrereq);
          Ctx.TraceBuilder.pop();
          for (unsigned I = 0; I < CallPrereq.size(); ++I)
            EdgeConj.push_back(CallPrereq[I]);

          std::string Suffix = format_str("_CS%p", E.CS->getInstruction());
          appendFormalActualEqs(E.OutSmry, E.CS, Suffix, EdgeConj);
          if (auto *RetNode = E.OutSmry->getReturnNode()) {
            SMTExpr CSOExpr = Ctx.Solver->getOrInsertExpr(CSO);
            SMTExpr RetExpr = Ctx.Fctry->createBitVecConst(
                detail::encodingSymbol(RetNode) + Suffix,
                CSOExpr.getBitVecSize());
            EdgeConj.push_back(RetExpr == CSOExpr);
          }
          for (const SummaryCacheItem &Item :
               E.OutSmry->getNonSymDepsCache()) {
            SMTExpr Renamed = getTranslatedRenamedSummary(SummaryCacheItem(
                Item.constraints, Item.suffix + Suffix, Item.depth + 1));
            EdgeConj.push_back(Renamed);
          }
          for (const SummaryCacheItem &Item : E.OutSmry->getSymbDepsCache()) {
            SMTExpr Renamed = getTranslatedRenamedSummary(SummaryCacheItem(
                Item.constraints, Item.suffix + Suffix, Item.depth + 1));
            EdgeConj.push_back(Renamed);
          }
        }

        if (LocalSccId[LU] == LocalSccId[LV])
          EdgeConj.push_back(RankExpr[LU].basic_ult(RankExpr[LV]));

        SMTExpr EdgeCond = EdgeConj.toAndExpr();
        SMTExpr Branch =
            (LU == LocalArg) ? EdgeCond : (ReachExpr[LU] && EdgeCond);
        EdgeBranchExpr[LocalEIdx] = Branch;
        InDisj.push_back(Branch);
      }

      if (InDisj.empty())
        Ctx.Solver->add(!ReachExpr[LV]);
      else
        Ctx.Solver->add((!ReachExpr[LV]) || InDisj.toOrExpr());
    }

    if (LocalTarget != LocalArg)
      Ctx.Solver->add(ReachExpr[LocalTarget]);

    if (!TargetRetNode &&
        T.Site->getParentBasicBlock() != TargetNode->getParentBasicBlock()) {
      auto Deps =
          ctrlDepsPair(*Ctx.Solver, T.Site->getParentBasicBlock(), Ctx.Graph,
                       TargetNode->getParentBasicBlock());
      Ctx.Solver->addAll(Deps.first);
      Ctx.Solver->addAll(Deps.second);
    }

    inlineReturnSymbolicSummary(Src);

    Ctx.TraceBuilder.push();
    if (Ctx.TraceBuilder.recentObj() != TargetNode)
      Ctx.TraceBuilder.add(TargetNode);
    SMTExprVec Prereq = Ctx.Fctry->createEmptySMTExprVec();
    Ctx.Vuln->setPrerequisites(Ctx.Solver, T.Site, Ctx.TraceBuilder, Prereq);
    Ctx.TraceBuilder.pop();
    Ctx.Solver->addAll(Prereq);

    unsigned BaseDepth = 0;
    if (T.Kind == TK_CallInput || T.Kind == TK_SourceWrapper) {
      const auto *CS = cast<GuardedValueFlowCallSite>(T.Site);
      std::string Suffix = format_str("_CS%p", CS->getInstruction());
      for (const SummaryCacheItem &Item :
           T.CalleeInSmry->getNonSymDepsCache()) {
        Ctx.NonSymDepsCache.push_back(SummaryCacheItem(
            Item.constraints, Item.suffix + Suffix, Item.depth + 1));
      }
      for (const SummaryCacheItem &Item : T.CalleeInSmry->getSymbDepsCache()) {
        Ctx.SymbDepsCache.push_back(SummaryCacheItem(
            Item.constraints, Item.suffix + Suffix, Item.depth + 1));
      }
      matchFormalActual(T.CalleeInSmry, CS, Suffix);
      inlineReturnSymbolicSummary(Src);
      BaseDepth = T.CalleeInSmry->getInlineDepth() + 1;
    }

    auto DagRes = Ctx.Solver->check();
    if (DagRes == SMTSolver::SMTRT_Unknown) {
      Ctx.Solver->pop();
      Ctx.popState();
      Ctx.TimeChecker->checkNow();
      continue;
    }
    if (DagRes == SMTSolver::SMTRT_Sat) {
      SMTModel Model = Ctx.Solver->getSMTModel();
      std::vector<size_t> WitnessEdges;
      std::vector<bool> SeenInWitness(RelNodes.size(), false);
      size_t Cur = LocalTarget;
      SeenInWitness[Cur] = true;
      bool Extracted = (Cur == LocalArg);

      while (Cur != LocalArg) {
        size_t ChosenEdge = static_cast<size_t>(-1);
        for (size_t LocalEIdx : RelInEdges[Cur]) {
          size_t LU = GlobalToLocal[Edges[RelEdgeGlobal[LocalEIdx]].From];
          if (SeenInWitness[LU])
            continue;
          auto Eval = Model.getBoolValue(EdgeBranchExpr[LocalEIdx], true);
          if (Eval.first && Eval.second) {
            ChosenEdge = LocalEIdx;
            break;
          }
        }
        if (ChosenEdge == static_cast<size_t>(-1))
          break;
        WitnessEdges.push_back(ChosenEdge);
        Cur = GlobalToLocal[Edges[RelEdgeGlobal[ChosenEdge]].From];
        SeenInWitness[Cur] = true;
        if (Cur == LocalArg)
          Extracted = true;
      }

      if (!Extracted) {
        WitnessEdges.clear();
        std::vector<size_t> PrevNode(RelNodes.size(), static_cast<size_t>(-1));
        std::vector<size_t> PrevEdge(RelNodes.size(), static_cast<size_t>(-1));
        std::vector<size_t> Q{LocalArg};
        PrevNode[LocalArg] = LocalArg;
        for (size_t QI = 0; QI < Q.size() &&
                            PrevNode[LocalTarget] == static_cast<size_t>(-1);
             ++QI) {
          size_t U = Q[QI];
          for (size_t LocalEIdx = 0; LocalEIdx < RelEdgeGlobal.size();
               ++LocalEIdx) {
            const auto &E = Edges[RelEdgeGlobal[LocalEIdx]];
            if (GlobalToLocal[E.From] != U)
              continue;
            size_t V = GlobalToLocal[E.To];
            if (PrevNode[V] == static_cast<size_t>(-1)) {
              PrevNode[V] = U;
              PrevEdge[V] = LocalEIdx;
              Q.push_back(V);
            }
          }
        }
        if (PrevNode[LocalTarget] != static_cast<size_t>(-1)) {
          for (size_t C = LocalTarget; C != LocalArg; C = PrevNode[C])
            WitnessEdges.push_back(PrevEdge[C]);
          Extracted = true;
        }
      }

      if (Extracted) {
        std::reverse(WitnessEdges.begin(), WitnessEdges.end());
        unsigned SummaryDepth = BaseDepth;
        Ctx.TraceBuilder.push();
        for (size_t LocalEIdx : WitnessEdges) {
          const auto &E = Edges[RelEdgeGlobal[LocalEIdx]];
          const GuardedValueFlowNode *ToNode = Nodes[E.To];
          if (E.CS && E.OutSmry) {
            SummaryDepth = std::max<unsigned>(
                SummaryDepth, E.OutSmry->getInlineDepth() + 1);
            if (isa<GuardedValueFlowArgumentNode>(E.OutSmry->getSourceNode()) &&
                !E.OutSmry->getSourceSite()) {
              Ctx.TraceBuilder.add(E.CS);
            }
            Ctx.TraceBuilder.add(E.OutSmry->getTrace());
          }
          if (Ctx.TraceBuilder.recentObj() != ToNode)
            Ctx.TraceBuilder.add(ToNode);
        }
        if (Ctx.TraceBuilder.recentObj() != TargetNode)
          Ctx.TraceBuilder.add(TargetNode);
        Ctx.TraceBuilder.add(T.Site);

        if (T.Kind == TK_Return) {
          OutputSummary *OutSmry = createOutputSummary(
              Ctx.Solver->assertions(), Ctx.TraceBuilder.snapshot(),
              &Ctx.Solver->getUsedFunctionArguments(), SummaryDepth);
          addCachedConstraintsToSummary(OutSmry);
          Ctx.Smry->OutSmrys[TargetNode].insert(OutSmry);
        } else {
          if (T.Kind == TK_CallInput || T.Kind == TK_SourceWrapper)
            Ctx.TraceBuilder.add(T.CalleeInSmry->getTrace());
          InputSummary *InSmry = createInputSummary(
              Ctx.Solver->assertions(), Ctx.TraceBuilder.snapshot(),
              &Ctx.Solver->getUsedFunctionArguments(), SummaryDepth);
          addCachedConstraintsToSummary(InSmry);
          auto &TargetMap = (T.Kind == TK_Sink || T.Kind == TK_CallInput)
                                ? Ctx.Smry->InSmrys
                                : Ctx.Smry->TaintSourceWrapperSmrys;
          TargetMap[ArgNode].insert(InSmry);
        }
        Ctx.TraceBuilder.pop();
      }
    }

    Ctx.Solver->pop();
    Ctx.popState();
  }

  return true;
}

void SummaryInliner::inlineCalleeInSummary(
    Traversal &Runner, const GuardedValueFlowCallSite *CS,
    InputSummary *CalleeInSmry, Vulnerability::ValueSitePairType Src,
    const GuardedValueFlowNode *ActualNode, unsigned Depth, int Case,
    InSummaryCheckCache *CheckCache,
    const std::vector<Z3_ast> *VerifiedPrereqAsts) {
  Ctx.TimeChecker->check();

  if (Runner.allGoalsReportedForCurrentSrc())
    return;

  if (Runner.isSrcGoalTrackingActive() && Case == 0 && Runner.canReport(Src) &&
      Runner.hasReportedCallSink(ActualNode, CS, CalleeInSmry)) {
    return;
  }

  if (Case != 1 && CalleeInSmry->getInlineDepth() >= GSAFOptions::InlineDepth)
    return;

  InSummaryCheckKey CacheKey;
  bool HasCachedResult = false;
  SMTSolver::SMTResultType Result = SMTSolver::SMTRT_Uncheck;
  if (CheckCache) {
    CacheKey.first = CalleeInSmry->getFunction();
    const auto &Inputs = CalleeInSmry->getInputs();
    CacheKey.second.assign(Inputs.begin(), Inputs.end());
    std::sort(CacheKey.second.begin(), CacheKey.second.end());
    auto It = CheckCache->find(CacheKey);
    if (It != CheckCache->end()) {
      HasCachedResult = true;
      Result = It->second;
      if (Result != SMTSolver::SMTRT_Sat) {
        GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t Inlining input summary leads unsat (cached)!\n");
        return;
      }
    }
  }

  std::string RenamingSuffix = format_str("_CS%p", CS->getInstruction());

  Ctx.pushState();
  Ctx.Solver->push();

  for (SummaryCacheItem Item : CalleeInSmry->getNonSymDepsCache()) {
    Ctx.NonSymDepsCache.push_back(SummaryCacheItem(
        Item.constraints, Item.suffix + RenamingSuffix, Item.depth + 1));
  }
  for (SummaryCacheItem Item : CalleeInSmry->getSymbDepsCache()) {
    Ctx.SymbDepsCache.push_back(SummaryCacheItem(
        Item.constraints, Item.suffix + RenamingSuffix, Item.depth + 1));
  }

  bool OnlyFreshEqualities = matchFormalActual(CalleeInSmry, CS, RenamingSuffix);
  bool InlinedRetSym = inlineReturnSymbolicSummary(Src);

  Ctx.Solver->push();
  Ctx.Solver->addAll(Ctx.CtrlConds.getCacheVector());
  SMTExprVec Prereq = Ctx.Solver->getSMTFactory().createEmptySMTExprVec();
  if (ActualNode) {
    Ctx.Vuln->setPrerequisites(Ctx.Solver, CS, Ctx.TraceBuilder, Prereq);
    Ctx.Solver->addAll(Prereq);
  }
  if (!HasCachedResult) {
    if (VerifiedPrereqAsts && OnlyFreshEqualities && !InlinedRetSym &&
        Ctx.CtrlConds.empty() &&
        canonicalExprAsts(Prereq) == *VerifiedPrereqAsts) {
      Result = SMTSolver::SMTRT_Sat;
    } else {
      Result = Ctx.Solver->check();
    }
    if (CheckCache)
      (*CheckCache)[CacheKey] = Result;
  }

  if (Result == SMTSolver::SMTRT_Sat && Runner.canReport(Src) && Case == 0) {
    Ctx.TraceBuilder.push();
    Ctx.TraceBuilder.add(CS);
    Ctx.TraceBuilder.add(CalleeInSmry->getTrace());
    auto Trace = Ctx.TraceBuilder.snapshot();
    Ctx.TraceBuilder.pop();

    if (Runner.tryReport(Trace))
      Runner.markCallSinkReported(ActualNode, CS, CalleeInSmry);

    Ctx.Solver->pop();
  } else {
    Ctx.Solver->pop();

    if (Result == SMTSolver::SMTRT_Sat) {
      Ctx.TraceBuilder.push();
      Ctx.TraceBuilder.add(CS);
      Ctx.TraceBuilder.add(CalleeInSmry->getTrace());

      if (Case == 1) {
        Ctx.pushState();
        Ctx.Solver->push();

        Runner.runForwardSearch(Src.first, std::make_pair(Src.first, CS),
                                Depth);

        Ctx.Solver->pop();
        Ctx.popState();
      } else if (Case == 0) {
        InputSummary *InSmry = createInputSummary(
            Ctx.Solver->assertions(), Ctx.TraceBuilder.snapshot(),
            &Ctx.Solver->getUsedFunctionArguments(), Depth);

        addCachedConstraintsToSummary(InSmry);
        GSAF_DEBUG_TRACE(Ctx, dbgs() << *InSmry << "\n");

        Ctx.Smry
            ->InSmrys[isa<GuardedValueFlowArgumentNode>(Src.first) &&
                              !Src.second
                          ? Src.first
                          : nullptr]
            .insert(InSmry);
      } else {
        assert(Case == 2);
        InputSummary *InSmry = createInputSummary(
            Ctx.Solver->assertions(), Ctx.TraceBuilder.snapshot(),
            &Ctx.Solver->getUsedFunctionArguments(), Depth);

        addCachedConstraintsToSummary(InSmry);
        GSAF_DEBUG_TRACE(Ctx, dbgs() << *InSmry << "\n");

        assert(isa<GuardedValueFlowArgumentNode>(Src.first) && !Src.second);
        Ctx.Smry->TaintSourceWrapperSmrys[Src.first].insert(InSmry);
      }

      Ctx.TraceBuilder.pop();
    } else {
      GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t Inlining input summary leads unsat!\n");
    }
  }
  Ctx.Solver->pop();
  Ctx.popState();
}

void SummaryInliner::inlineCalleeOutSummary(
    Traversal &Runner, const GuardedValueFlowCallSite *CS,
    OutputSummary *OutSmry,
    const GuardedValueFlowCallOutputNode *CallSiteOutput,
    Vulnerability::ValueSitePairType Src, unsigned Depth, int Case) {
  auto *RetNode = OutSmry->getReturnNode();
  assert(RetNode);

  if (Runner.allGoalsReportedForCurrentSrc())
    return;

  if (OutSmry->getInlineDepth() >= GSAFOptions::InlineDepth) {
    assert(isa<GuardedValueFlowArgumentNode>(OutSmry->getSourceNode()) &&
           "Such summaries have been removed during initialization!");
    return;
  }

  Ctx.TraceBuilder.push();
  if (isa<GuardedValueFlowArgumentNode>(OutSmry->getSourceNode()) &&
      !OutSmry->getSourceSite()) {
    Ctx.TraceBuilder.add(CS);
  }

  Ctx.TraceBuilder.add(OutSmry->getTrace());
  if (Case == 0 && Ctx.Vuln->checkNode(CallSiteOutput, Ctx.TraceBuilder)) {
    GSAF_DEBUG_TRACE(Ctx, dbgs() << "\t " << GSAF_SKIP_STR << *CallSiteOutput
                                 << "...\n");
    Ctx.TraceBuilder.pop();
    return;
  }

  Ctx.Solver->push();
  Ctx.pushState();

  std::string RenamingSuffix = format_str("_CS%p", CS->getInstruction());

  if (isa<GuardedValueFlowArgumentNode>(OutSmry->getSourceNode()) &&
      !OutSmry->getSourceSite()) {
  } else {
    // If it does not start from an argument, the initial control deps must be
    // satisfied; otherwise the output summary cannot happen.
    Ctx.Solver->addAll(Ctx.Solver->getCtrlDeps(CallSiteOutput));
  }

  for (const SummaryCacheItem &Item : OutSmry->getNonSymDepsCache()) {
    Ctx.NonSymDepsCache.push_back(SummaryCacheItem(
        Item.constraints, Item.suffix + RenamingSuffix, Item.depth + 1));
  }
  for (const SummaryCacheItem &Item : OutSmry->getSymbDepsCache()) {
    Ctx.SymbDepsCache.push_back(SummaryCacheItem(
        Item.constraints, Item.suffix + RenamingSuffix, Item.depth + 1));
  }

  matchFormalActual(OutSmry, CS, RenamingSuffix);

  if (RetNode) {
    SMTExpr CSOExpr = Ctx.Solver->getOrInsertExpr(CallSiteOutput);
    SMTExpr RetExpr = Ctx.Solver->getSMTFactory().createBitVecConst(
        detail::encodingSymbol(RetNode) + RenamingSuffix,
        CSOExpr.getBitVecSize());
    Ctx.Solver->add(RetExpr == CSOExpr);
  }

  Ctx.CallSiteOutputCache.add(CallSiteOutput);

  if (Case == 0) {
    Runner.bottomUpDepthFirstSearch(CallSiteOutput, nullptr, Src, Depth);
  } else {
    assert(Case == 1);

    auto *OutSmrySrc = OutSmry->getSourceNode();
    if (auto *Arg = dyn_cast_or_null<GuardedValueFlowArgumentNode>(OutSmrySrc)) {
      if (nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                     GuardedValueFlowNode>(OutSmrySrc)) {
        if (Arg->getIndex() < CS->getCommonInputs().size())
          Runner.search(CS->getCommonInput(Arg->getIndex()), nullptr, Src, Depth);
      } else if (nodeOfKind<GuardedValueFlowNode::Kind::PseudoArgument,
                            GuardedValueFlowNode>(OutSmrySrc)) {
        if (auto *PseudoInput =
                CS->getPseudoInput(OutSmry->getFunction(), Arg->getIndex())) {
          Runner.search(PseudoInput, nullptr, Src, Depth);
        }
      } else if (nodeOfKind<GuardedValueFlowNode::Kind::VariableArgument,
                            GuardedValueFlowNode>(OutSmrySrc)) {
        for (size_t I = 0; I < CS->getCommonInputs().size(); ++I) {
          if (auto *Actual = CS->getCommonInput(I))
            Runner.search(Actual, nullptr, Src, Depth);
        }
      }
    }
  }

  Ctx.Solver->pop();
  Ctx.TraceBuilder.pop();
  Ctx.popState();
}

} // namespace lotus::gsaf
