#include "Checker/Framework/Subcommands.h"
#include "Checker/GSAF/API/Vulnerability.h"
#include "Checker/GSAF/API/VulnerabilityRegistry.h"
#include "Checker/GSAF/Report/ReportDecorator.h"
#include "Utils/LLVM/CallUtils.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>
#include <llvm/Support/CommandLine.h>

namespace lotus {
namespace gsaf {

using namespace llvm;
using namespace lotus::reporting;

static cl::opt<bool> EnableUndefNode(
    "gsaf.uuv-enable-undef-node",
    cl::sub(lotus::checker::tooling::gsafSubCommand()),
    cl::desc("Use memory-level undef nodes as undef sources."), cl::Hidden,
    cl::init(true));

namespace {

bool isUndefText(const std::string &Text) {
  return Text == "undef" || Text == ReportDecorator::UNDEF_DESC ||
         Text == reporting::ReportDecorator::decorator_emph_str("undef") ||
         Text == reporting::ReportDecorator::decorator_emph_str(
                     ReportDecorator::UNDEF_DESC);
}

bool isDirectCalleeOperand(const GuardedValueFlowCallSite *CS,
                           const GuardedValueFlowNode *Node) {
  if (!CS || !Node)
    return false;
  const auto *CB = dyn_cast_or_null<CallBase>(CS->getInstruction());
  return CB && !CB->getCalledFunction() && !CS->isCommonInput(Node) &&
         Node->getLLVMValue() == CB->getCalledOperand();
}

} // namespace

RegisterDecoratorEventWithOneArgument(GSAFUUVValueMaybeUndefined,
                                      " ($(1) is undefined)", "");
RegisterDecoratorEventWithNoArgument(GSAFUUVReturnMaybeUndefined,
                                     " (The return value is undefined)", "");
RegisterVulnerabilityDescriptionEvent(GSAFUUVDesc,
                                      "Use of Uninitialized Variable",
                                      "CWE-457");

/// Report decorator for path-sensitive uninitialized-value traces.
class GSAFUUVReportDecorator : public GSAFReportDecorator {
private:
  const VulnerabilityTrace *ActiveTrace = nullptr;

  void pushUsedValueFallback(const DiagnosticLocation &DbgLoc, Value *Val) {
    if (Val && !isa<UndefValue>(Val)) {
      pushGeneralValueUsedEvent(DbgLoc,
                                getValueEvent(Val, &DbgLoc).makeTip());
    } else {
      pushGeneralValueUsedEvent(
          DbgLoc, reporting::ReportDecorator::decorator_emph_str(
                      ReportDecorator::UNDEF_DESC));
    }
  }

public:
  void buildFromTrace(std::shared_ptr<VulnerabilityTrace> &Trace,
                      bool IsFinalize = true) override {
    ActiveTrace = Trace.get();
    GSAFReportDecorator::buildFromTrace(Trace, IsFinalize);
    ActiveTrace = nullptr;
  }

protected:
  void procInstruction(const DiagnosticLocation &DbgLoc, Instruction *Inst,
                       Value *Val) override {
    if (!Inst)
      return;
    const int Before = size();
    GSAFReportDecorator::procInstruction(DbgLoc, Inst, Val);
    if (size() == Before && isa<CmpInst>(Inst)) {
      pushUsedValueFallback(DbgLoc, Val);
    }
  }
  void procGlobalVariable(const DiagnosticLocation &DbgLoc, GlobalVariable *GV,
                          Value *Val) override {
    if (!GV || !GV->hasInitializer())
      return;
    GSAFReportDecorator::procGlobalVariable(DbgLoc, GV, Val);
    if (!Val || !isa<ConstantPointerNull>(Val)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(
              getValueEvent(GV)));
    }
  }

  void procReturnInst(const DiagnosticLocation &DbgLoc, ReturnInst *RI,
                      Value *Val) override {
    GSAFReportDecorator::procReturnInst(DbgLoc, RI, Val);
    if (!Val || !isa<ConstantPointerNull>(Val)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVReturnMaybeUndefinedEvent());
    }
  }

  void procPhiInst(const DiagnosticLocation &DbgLoc, PHINode *Phi,
                   Value *Val) override {
    GSAFReportDecorator::procPhiInst(DbgLoc, Phi, Val);
    DiagnosticEvent *LastEvent = empty() ? nullptr : back();
    if (LastEvent && LastEvent->getIRSource() == Phi && Val) {
      const DiagnosticText &Desc = getValueEvent(Val);
      const std::string Tip = Desc.makeTip();
      if (!isUndefText(Tip)) {
        appendLastStepDescription(
            ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(
                getValueEvent(Val)));
      }
    }
  }

  void pushCallsiteCommonArgEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &ArgName, int ArgIdx,
                                  const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteCommonArgEvent(DbgLoc, ArgName, ArgIdx,
                                                    FuncName);
    if (!isUndefText(ArgName)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(ArgName));
    }
  }

  void pushCallsiteCommonArgEvent(const DiagnosticLocation &DbgLoc,
                                  const DiagnosticText &ArgName, int ArgIdx,
                                  const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteCommonArgEvent(DbgLoc, ArgName, ArgIdx,
                                                    FuncName);
    if (!isUndefText(ArgName.makeTip())) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(ArgName));
    }
  }

  void pushCallsitePseudoArgEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &FullAccessPath,
                                  const std::string &FuncName,
                                  const std::string &ArgName,
                                  int ArgIdx) override {
    GSAFReportDecorator::pushCallsitePseudoArgEvent(DbgLoc, FullAccessPath,
                                                    FuncName, ArgName, ArgIdx);
    if (!isUndefText(FullAccessPath)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(FullAccessPath));
    }
  }

  void pushCallsiteVaArgEvent(const DiagnosticLocation &DbgLoc,
                              const std::string &ArgName,
                              const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteVaArgEvent(DbgLoc, ArgName, FuncName);
    if (!isUndefText(ArgName)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(ArgName));
    }
  }

  void pushCallsiteVaArgEvent(const DiagnosticLocation &DbgLoc,
                              const DiagnosticText &ArgName,
                              const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteVaArgEvent(DbgLoc, ArgName, FuncName);
    if (!isUndefText(ArgName.makeTip())) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(ArgName));
    }
  }

  void pushCallsiteCommonRetEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &RetValName,
                                  const std::string &FuncName,
                                  bool IsLeftValueCallExpr = true) override {
    GSAFReportDecorator::pushCallsiteCommonRetEvent(
        DbgLoc, RetValName, FuncName, IsLeftValueCallExpr);
    if (!isUndefText(RetValName)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(RetValName));
    }
  }

  void pushCallsitePseudoRetEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &FullAccessPath,
                                  const std::string &FuncName,
                                  const std::string &ArgName, int ArgIdx,
                                  const std::string &FormalArgName,
                                  bool IsLeftValueCallExpr = true) override {
    GSAFReportDecorator::pushCallsitePseudoRetEvent(
        DbgLoc, FullAccessPath, FuncName, ArgName, ArgIdx, FormalArgName,
        IsLeftValueCallExpr);
    if (!isUndefText(FullAccessPath)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(FullAccessPath));
    }
  }

  void pushFunctionPseudoRetEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &FullAccessPath,
                                  const std::string &ArgName,
                                  int ArgIdx) override {
    GSAFReportDecorator::pushFunctionPseudoRetEvent(DbgLoc, FullAccessPath,
                                                    ArgName, ArgIdx);
    if (!isUndefText(FullAccessPath)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFUUVValueMaybeUndefinedEvent(FullAccessPath));
    }
  }

  void postProcess() override {
    if (empty() && ActiveTrace && ActiveTrace->tail()) {
      if (Instruction *TailInst = ActiveTrace->tail()->getDebugInstruction()) {
        DiagnosticLocation DbgLoc(TailInst, *DIA);
        const GuardedValueFlowNode *TailNode =
            ActiveTrace->get_length() >= 2
                ? dyn_cast_or_null<GuardedValueFlowNode>(
                      ActiveTrace->at(ActiveTrace->get_length() - 2))
                : nullptr;
        pushUsedValueFallback(DbgLoc,
                              TailNode ? TailNode->getLLVMValue() : nullptr);
      }
    }
    appendLastStepDescription(ReportDecorator::getGSAFUUVDescEvent());
  }
};

/// Path-sensitive use-of-uninitialized-variable checker
/// (`gsaf.uninitialized-read`).
class UseOfUninitializedVariable : public SinkMustNotReachVulnerability {
public:
  UseOfUninitializedVariable()
      : SinkMustNotReachVulnerability(BUG_UUV(GET_FULL_NAME)) {}

  void setSources(const GuardedValueFlowGraph *Graph,
                  std::vector<ValueSitePairType> &Sources) override;
  void setPrerequisites(GuardedValueFlowSolver *Solver,
                        const GuardedValueFlowSite *CurrSite,
                        const VulnerabilityTraceBuilder &TraceHistory,
                        SMTExprVec &Prerequisites) override {}
  bool checkNode(const GuardedValueFlowNode *Node,
                 const VulnerabilityTraceBuilder &TraceHistory) override;
  SiteType checkSite(const GuardedValueFlowSite *CurrSite,
                     const VulnerabilityTraceBuilder &TraceHistory) override;

  bool isPotentialSinkCallSite(const GuardedValueFlowCallSite *CS,
                               const GuardedValueFlowNode *Node) const override {
    return CS && Node &&
           (CS->isCommonInput(Node) || isDirectCalleeOperand(CS, Node));
  }

  bool isPotentialNonCallRelevantSite(
      const GuardedValueFlowSite *Site,
      const GuardedValueFlowNode *Node) const override {
    if (!Site)
      return false;
    if (isa<GuardedValueFlowReturnSite>(Site)) {
      const Function *Fn = Site->getParentFunction();
      return Fn && !llvm_utils::isDestructor(Fn) &&
             nodeOfKind<GuardedValueFlowNode::Kind::CommonReturn,
                        GuardedValueFlowNode>(Node);
    }
    return !isa<GuardedValueFlowGEPReferenceSite>(Site) &&
           !isa<GuardedValueFlowAllocSite>(Site) &&
           Site->getKind() != GuardedValueFlowSite::Kind::Unknown;
  }

  GSAFReportDecorator *allocNewDecorator() override {
    return new GSAFUUVReportDecorator;
  }
};

void UseOfUninitializedVariable::setSources(
    const GuardedValueFlowGraph *Graph,
    std::vector<ValueSitePairType> &Sources) {
  for (const auto &NodePtr : Graph->nodes()) {
    const GuardedValueFlowNode *Node = NodePtr.get();
    if (!Node)
      continue;

    Value *Val = Node->getLLVMValue();
    if (Val && isa<UndefValue>(Val)) {
      Sources.emplace_back(Node, nullptr);
      continue;
    }

    if (EnableUndefNode.getValue() &&
        Node->getKind() == GuardedValueFlowNode::Kind::UndefValue && !Val) {
      Sources.emplace_back(Node, nullptr);
    }
  }
}

bool UseOfUninitializedVariable::checkNode(
    const GuardedValueFlowNode *Node, const VulnerabilityTraceBuilder &) {
  assert(Node);
  return nodeOfKind<GuardedValueFlowNode::Kind::CommonArgument,
                    GuardedValueFlowNode>(Node) ||
         nodeOfKind<GuardedValueFlowNode::Kind::VariableArgument,
                    GuardedValueFlowNode>(Node);
}

Vulnerability::SiteType UseOfUninitializedVariable::checkSite(
    const GuardedValueFlowSite *CurrSite,
    const VulnerabilityTraceBuilder &TraceHistory) {
  auto *Node = TraceHistory.recentObjAs<GuardedValueFlowNode>();
  assert(Node);

  if (checkNode(Node, TraceHistory))
    return ST_Others;

  if (isa<GuardedValueFlowReturnSite>(CurrSite)) {
    if (nodeOfKind<GuardedValueFlowNode::Kind::CommonReturn,
                   GuardedValueFlowNode>(Node)) {
      const Function *Fn = CurrSite->getParentFunction();
      if (Fn && llvm_utils::isDestructor(Fn))
        return ST_Others;
      return ST_Sink;
    }
    return ST_Return;
  }

  if (const auto *CS = dyn_cast<GuardedValueFlowCallSite>(CurrSite)) {
    if (CS->isCommonInput(Node) || isDirectCalleeOperand(CS, Node))
      return ST_Sink;
    return ST_Call;
  }

  if (!isa<GuardedValueFlowGEPReferenceSite>(CurrSite) &&
      !isa<GuardedValueFlowAllocSite>(CurrSite) &&
      CurrSite->getKind() != GuardedValueFlowSite::Kind::Unknown) {
    return ST_Sink;
  }

  return ST_Others;
}

void registerUseOfUninitializedVariable() {
  static VulnerabilityRegistry<UseOfUninitializedVariable> X(
      "gsaf.uninitialized-read",
      "Run path-sensitive use-of-uninitialized-variable checker.",
      "gsaf.experimental");
}

} // namespace gsaf
} // namespace lotus
