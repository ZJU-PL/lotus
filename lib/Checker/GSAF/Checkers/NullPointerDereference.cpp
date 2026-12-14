#include "Analysis/NullPointer/CastFailureAnalysis.h"
#include "Analysis/NullPointer/ContextSensitiveNullCheckAnalysis.h"
#include "Checker/Framework/Subcommands.h"
#include "Checker/GSAF/API/Models.h"
#include "Checker/GSAF/API/Vulnerability.h"
#include "Checker/GSAF/API/VulnerabilityRegistry.h"
#include "Checker/GSAF/Engine/Checker.h"
#include "Checker/GSAF/Report/ReportDecorator.h"
#include "Checker/GSAF/Support/Options.h"
#include "Utils/LLVM/CallUtils.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>
#include <llvm/Support/CommandLine.h>

namespace lotus {
namespace gsaf {

using namespace llvm;
using namespace lotus::reporting;

static cl::opt<bool> EnableNullAnalysis(
    "gsaf.npd-enable-null-analysis",
    cl::sub(lotus::checker::tooling::gsafSubCommand()),
    cl::desc("Use lightweight null pointer analysis to exclude must-not-null "
             "nodes."),
    cl::Hidden, cl::init(true));

namespace {

bool isGuaranteedNonNullValue(const Value *V) {
  if (!V || !V->getType()->isPointerTy())
    return false;
  V = V->stripPointerCastsAndAliases();
  if (isa<AllocaInst>(V))
    return true;
  if (const auto *GV = dyn_cast<GlobalValue>(V))
    return !GV->hasExternalWeakLinkage();
  if (const auto *Arg = dyn_cast<Argument>(V))
    return Arg->hasNonNullAttr();
  if (const auto *CB = dyn_cast<CallBase>(V))
    return CB->hasRetAttr(Attribute::NonNull);
  return false;
}

bool isNullText(const std::string &Text) {
  return Text == "null" ||
         Text == reporting::ReportDecorator::decorator_emph_str("null");
}

} // namespace

RegisterDecoratorEventWithOneArgument(GSAFNPDValueMaybeNull,
                                      " ($(1) can be null)", "");
RegisterDecoratorEventWithNoArgument(GSAFNPDReturnMaybeNull,
                                     " (The return value can be null)", "");
RegisterDecoratorEventWithFiveArguments(
    GSAFNPDCallSitePseudoRetOnCommonArg,
    "Function $(2) modifies the value $(1) to null, where $(3) is used as the "
    "$(4) parameter ($(5))",
    "");
RegisterDecoratorEventWithThreeArguments(
    GSAFNPDCallSitePseudoRetOnGlobal,
    "Function $(2) modifies the value $(1) to null, where $(3) is a global "
    "variable",
    "");
RegisterDecoratorEventWithThreeArguments(
    GSAFNPDCallSitePseudoRetOnCommonRet,
    "Function $(2) modifies the value $(1) to null, where $(3) gets the return "
    "value",
    "");
RegisterDecoratorEventWithTwoArguments(
    GSAFNPDCallSitePseudoRetOnCommonRetRightValue,
    "Function $(2) modifies the value $(1) to null", "");
RegisterDecoratorEventWithTwoArguments(
    GSAFNPDCallSitePseudoRetOnUnknownSource,
    "Function $(2) modifies the value $(1) to null", "");
RegisterDecoratorEventWithNoArgument(
    GSAFNPDFunctionUndefRet,
    "Return an undefined value to its caller, which can be null", "");
RegisterDecoratorEventWithOneArgument(
    GSAFNPDFunctionCommonRet, "Return $(1) to caller, which can be null", "");
RegisterDecoratorEventWithThreeArguments(
    GSAFNPDFunctionPseudoRetOnCommonArg,
    "Program reaches the return point, modifying the value $(1) to null, where "
    "$(2) is used as the $(3) parameter",
    "");
RegisterDecoratorEventWithTwoArguments(
    GSAFNPDFunctionPseudoRetOnGlobal,
    "Program reaches the return point, modifying the value $(1) to null, where "
    "$(2) is a global variable",
    "");
RegisterDecoratorEventWithTwoArguments(
    GSAFNPDFunctionPseudoRetOnCommonRet,
    "Program reaches the return point, modifying the value $(1) to null, where "
    "$(2) is the return value",
    "");
RegisterDecoratorEventWithOneArgument(
    GSAFNPDFunctionPseudoRetOnUnknownSource,
    "Program reaches the return point, modifying the value $(1) to null", "");
RegisterVulnerabilityDescriptionEvent(GSAFNPDDesc, "Null Pointer Dereference",
                                      "CWE-476, CWE-690");

/// Report decorator for path-sensitive null pointer dereference traces.
class GSAFNPDReportDecorator : public GSAFReportDecorator {
protected:
  void procGlobalVariable(const DiagnosticLocation &DbgLoc, GlobalVariable *GV,
                          Value *Val) override {
    GSAFReportDecorator::procGlobalVariable(DbgLoc, GV, Val);
    if (!isa<ConstantPointerNull>(Val)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDValueMaybeNullEvent(getValueEvent(GV)));
    }
  }

  void procReturnInst(const DiagnosticLocation &DbgLoc, ReturnInst *RI,
                      Value *Val) override {
    GSAFReportDecorator::procReturnInst(DbgLoc, RI, Val);
    if (!isNullText(getValueEvent(Val).makeTip())) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDReturnMaybeNullEvent());
    }
  }

  void procDivisionInst(const DiagnosticLocation &, Instruction *,
                        Value *) override {}

  void pushCallsiteCommonArgEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &ArgName, int ArgIdx,
                                  const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteCommonArgEvent(DbgLoc, ArgName, ArgIdx,
                                                    FuncName);
    if (!isNullText(ArgName)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDValueMaybeNullEvent(ArgName));
    }
  }

  void pushCallsiteCommonArgEvent(const DiagnosticLocation &DbgLoc,
                                  const DiagnosticText &ArgName, int ArgIdx,
                                  const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteCommonArgEvent(DbgLoc, ArgName, ArgIdx,
                                                    FuncName);
    if (!isNullText(ArgName.makeTip())) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDValueMaybeNullEvent(ArgName));
    }
  }

  void pushCallsitePseudoArgEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &FullAccessPath,
                                  const std::string &FuncName,
                                  const std::string &ArgName,
                                  int ArgIdx) override {
    GSAFReportDecorator::pushCallsitePseudoArgEvent(DbgLoc, FullAccessPath,
                                                    FuncName, ArgName, ArgIdx);
    if (!isNullText(FullAccessPath)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDValueMaybeNullEvent(FullAccessPath));
    }
  }

  void pushCallsiteVaArgEvent(const DiagnosticLocation &DbgLoc,
                              const std::string &ArgName,
                              const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteVaArgEvent(DbgLoc, ArgName, FuncName);
    if (!isNullText(ArgName)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDValueMaybeNullEvent(ArgName));
    }
  }

  void pushCallsiteVaArgEvent(const DiagnosticLocation &DbgLoc,
                              const DiagnosticText &ArgName,
                              const std::string &FuncName) override {
    GSAFReportDecorator::pushCallsiteVaArgEvent(DbgLoc, ArgName, FuncName);
    if (!isNullText(ArgName.makeTip())) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDValueMaybeNullEvent(ArgName));
    }
  }

  void pushCallsiteCommonRetEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &RetValName,
                                  const std::string &FuncName,
                                  bool IsLeftValueCallExpr = true) override {
    GSAFReportDecorator::pushCallsiteCommonRetEvent(
        DbgLoc, RetValName, FuncName, IsLeftValueCallExpr);
    if (!isNullText(RetValName)) {
      appendLastStepDescription(
          ReportDecorator::getGSAFNPDValueMaybeNullEvent(RetValName));
    }
  }

  void pushCallsitePseudoRetEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &FullAccessPath,
                                  const std::string &FuncName,
                                  const std::string &ArgName, int ArgIdx,
                                  const std::string &FormalArgName,
                                  bool IsLeftValueCallExpr = true) override {
    if (isNullText(FullAccessPath)) {
      GSAFReportDecorator::pushCallsitePseudoRetEvent(
          DbgLoc, FullAccessPath, FuncName, ArgName, ArgIdx, FormalArgName,
          IsLeftValueCallExpr);
      return;
    }
    if (ArgIdx > 0) {
      pushDecoratorEvent(DbgLoc, GSAFNPDCallSitePseudoRetOnCommonArg,
                         FullAccessPath, FuncName, ArgName,
                         getOrdinalEventDescription(ArgIdx + 1), FormalArgName);
      return;
    }
    switch (ArgIdx) {
    case DefaultReportDecorator::ARG_IDX_GLOBAL:
      pushDecoratorEvent(DbgLoc, GSAFNPDCallSitePseudoRetOnGlobal,
                         FullAccessPath, FuncName, ArgName);
      break;
    case DefaultReportDecorator::ARG_IDX_RETURN:
      if (IsLeftValueCallExpr) {
        pushDecoratorEvent(DbgLoc, GSAFNPDCallSitePseudoRetOnCommonRet,
                           FullAccessPath, FuncName, ArgName);
      } else {
        pushDecoratorEvent(DbgLoc,
                           GSAFNPDCallSitePseudoRetOnCommonRetRightValue,
                           FullAccessPath, FuncName);
      }
      break;
    default:
      pushDecoratorEvent(DbgLoc, GSAFNPDCallSitePseudoRetOnUnknownSource,
                         FullAccessPath, FuncName);
      break;
    }
  }

  void pushFunctionCommonRetEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &RetValName) override {
    if (isNullText(RetValName)) {
      GSAFReportDecorator::pushFunctionCommonRetEvent(DbgLoc, RetValName);
    } else if (RetValName == "undef" ||
               RetValName ==
                   reporting::ReportDecorator::decorator_emph_str("undef")) {
      pushReportDecoratorEventWithNoArg(DbgLoc, GSAFNPDFunctionUndefRet);
    } else {
      pushDecoratorEvent(DbgLoc, GSAFNPDFunctionCommonRet, RetValName);
    }
  }

  void pushFunctionPseudoRetEvent(const DiagnosticLocation &DbgLoc,
                                  const std::string &FullAccessPath,
                                  const std::string &ArgName,
                                  int ArgIdx) override {
    if (isNullText(FullAccessPath)) {
      GSAFReportDecorator::pushFunctionPseudoRetEvent(DbgLoc, FullAccessPath,
                                                      ArgName, ArgIdx);
      return;
    }
    if (ArgIdx > 0) {
      pushDecoratorEvent(DbgLoc, GSAFNPDFunctionPseudoRetOnCommonArg,
                         FullAccessPath, ArgName,
                         getOrdinalEventDescription(ArgIdx + 1));
      return;
    }
    switch (ArgIdx) {
    case DefaultReportDecorator::ARG_IDX_GLOBAL:
      pushDecoratorEvent(DbgLoc, GSAFNPDFunctionPseudoRetOnGlobal,
                         FullAccessPath, ArgName);
      break;
    case DefaultReportDecorator::ARG_IDX_RETURN:
      pushDecoratorEvent(DbgLoc, GSAFNPDFunctionPseudoRetOnCommonRet,
                         FullAccessPath, ArgName);
      break;
    default:
      pushDecoratorEvent(DbgLoc, GSAFNPDFunctionPseudoRetOnUnknownSource,
                         FullAccessPath);
      break;
    }
  }

  void postProcess() override {
    appendLastStepDescription(ReportDecorator::getGSAFNPDDescEvent());
  }
};

/// Path-sensitive null pointer dereference checker (`gsaf.null-deref`).
class NullPointerDereference : public SinkMustNotReachVulnerability {
private:
  GSAFModels *Models = nullptr;
  ContextSensitiveNullCheckAnalysis *CSNCA = nullptr;
  CastFailureAnalysis CFA;

  bool isDerefCallSite(const GuardedValueFlowCallSite *CS,
                       const GuardedValueFlowNode *Node) const;

public:
  NullPointerDereference()
      : SinkMustNotReachVulnerability(BUG_NPD(GET_FULL_NAME)) {}

  void setSources(const GuardedValueFlowGraph *Graph,
                  std::vector<ValueSitePairType> &Sources) override;
  void setPrerequisites(GuardedValueFlowSolver *Solver,
                        const GuardedValueFlowSite *CurrSite,
                        const VulnerabilityTraceBuilder &TraceHistory,
                        SMTExprVec &Prerequisites) override;
  bool checkNode(const GuardedValueFlowNode *Node,
                 const VulnerabilityTraceBuilder &TraceHistory) override;
  SiteType checkSite(const GuardedValueFlowSite *CurrSite,
                     const VulnerabilityTraceBuilder &TraceHistory) override;

  bool isPotentialSinkCallSite(const GuardedValueFlowCallSite *CS,
                               const GuardedValueFlowNode *Node) const override {
    return isDerefCallSite(CS, Node);
  }

  bool isPotentialNonCallRelevantSite(
      const GuardedValueFlowSite *Site,
      const GuardedValueFlowNode *Node) const override {
    const auto *DS = dyn_cast_or_null<GuardedValueFlowDereferenceSite>(Site);
    return DS && DS->getPointerOperand() == Node;
  }

  GSAFReportDecorator *allocNewDecorator() override {
    return new GSAFNPDReportDecorator;
  }

  void getAnalysisUsage(AnalysisUsage &AU) override {
    AU.addRequired<GSAFModels>();
    if (EnableNullAnalysis.getValue())
      AU.addRequired<ContextSensitiveNullCheckAnalysis>();
  }

  void initializeAnalysis(Pass *P) override {
    auto *Checker = static_cast<GSAFChecker *>(P);
    Models = &P->getAnalysis<GSAFModels>();
    if (EnableNullAnalysis.getValue())
      CSNCA = &P->getAnalysis<ContextSensitiveNullCheckAnalysis>();
    else
      CSNCA = nullptr;
    CFA.analyze(*Checker->getModule(), Checker->getDebugInfo(),
                Checker->getRenderer());
  }
};

bool NullPointerDereference::isDerefCallSite(
    const GuardedValueFlowCallSite *CS,
    const GuardedValueFlowNode *Node) const {
  if (!CS || !Node)
    return false;
  const auto *CB = dyn_cast_or_null<CallBase>(CS->getInstruction());
  if (!CB)
    return false;
  if (!CB->getCalledFunction() && !CS->isCommonInput(Node) &&
      Node->getLLVMValue() == CB->getCalledOperand())
    return true;

  Function *Callee = CB->getCalledFunction();
  if (!Callee)
    return false;

  if (Callee->isDeclaration() || Callee->isIntrinsic()) {
    if (Models) {
      if (const auto *DerefArgs = Models->getDereferencedArguments(Callee)) {
        const auto &Inputs = CS->getCommonInputs();
        for (unsigned Idx : *DerefArgs) {
          if (Idx < Inputs.size() && Inputs[Idx] == Node)
            return true;
        }
        return false;
      }
    }
    return !CS->getCommonInputs().empty() && CS->getCommonInput(0) == Node &&
           llvm_utils::isClassMemberFunction(*Callee);
  }

  return !CS->getCommonInputs().empty() && CS->getCommonInput(0) == Node &&
         llvm_utils::isClassMemberFunction(*Callee);
}

void NullPointerDereference::setSources(
    const GuardedValueFlowGraph *Graph,
    std::vector<ValueSitePairType> &Sources) {
  for (const auto &NodePtr : Graph->nodes()) {
    const GuardedValueFlowNode *Node = NodePtr.get();
    if (!Node || !Node->getType() || !Node->getType()->isPointerTy())
      continue;

    Value *Val = Node->getLLVMValue();
    if (!Val)
      continue;

    if (Node->getKind() == GuardedValueFlowNode::Kind::SimpleOperand &&
        isa<ConstantPointerNull>(Val)) {
      Sources.emplace_back(Node, nullptr);
      continue;
    }

    if (Node->getKind() != GuardedValueFlowNode::Kind::CallSiteCommonOutput)
      continue;

    auto *Inst = dyn_cast<Instruction>(Val);
    if (!Inst)
      continue;

    GuardedValueFlowCallSite *CS = Graph->findCallSite(Inst);
    if (!CS)
      continue;

    if (Models && Models->isHeapAllocSite(Inst)) {
      if (GSAFOptions::EnableHeapAllocFailure)
        Sources.emplace_back(Node, CS);
    } else if (Models && Models->isFileOpenSite(Inst)) {
      if (GSAFOptions::EnableFileAllocFailure)
        Sources.emplace_back(Node, CS);
    } else if (Function *Callee = CS->getCalledFunction()) {
      if (Models && Models->mayReturnNull(Callee))
        Sources.emplace_back(Node, CS);
    }
  }
}

void NullPointerDereference::setPrerequisites(
    GuardedValueFlowSolver *Solver, const GuardedValueFlowSite *,
    const VulnerabilityTraceBuilder &TraceHistory, SMTExprVec &Prerequisites) {
  if (auto *Recent = TraceHistory.recentObjAs<GuardedValueFlowNode>()) {
    SMTExpr Expr = Solver->getOrInsertExpr(Recent);
    if (Expr.isBitVector())
      Prerequisites.push_back(Expr == 0);
  }
}

bool NullPointerDereference::checkNode(
    const GuardedValueFlowNode *Node,
    const VulnerabilityTraceBuilder &TraceHistory) {
  if (!Node)
    return false;

  Type *Ty = Node->getType();
  if (!Ty || !Ty->isPointerTy())
    return isa<GuardedValueFlowArgumentNode>(Node);

  if (!EnableNullAnalysis.getValue())
    return false;

  if (Value *Val = Node->getLLVMValue()) {
    if (isGuaranteedNonNullValue(Val))
      return true;

    if (auto *PhiVal = dyn_cast<PHINode>(Val)) {
      if (const auto *LastNode =
              TraceHistory.recentObjAs<GuardedValueFlowNode>()) {
        if (auto *LastVal = LastNode->getLLVMValue();
            LastVal && isa<ConstantPointerNull>(LastVal)) {
          if (CFA.phiHasCastFailNullArg(PhiVal))
            return true;
        }
      }
    }
  }

  return false;
}

Vulnerability::SiteType NullPointerDereference::checkSite(
    const GuardedValueFlowSite *CurrSite,
    const VulnerabilityTraceBuilder &TraceHistory) {
  auto *Node = TraceHistory.recentObjAs<GuardedValueFlowNode>();
  assert(Node);

  if (checkNode(Node, TraceHistory))
    return ST_Others;

  if (EnableNullAnalysis.getValue() && CSNCA && Node->getType() &&
      Node->getType()->isPointerTy()) {
    if (Value *Val = Node->getLLVMValue(); Val && CurrSite->getInstruction()) {
      if (!CSNCA->mayNull(Val, CurrSite->getInstruction()))
        return ST_Others;
    }
  }

  if (const auto *DS = dyn_cast<GuardedValueFlowDereferenceSite>(CurrSite)) {
    return DS->getPointerOperand() == Node ? ST_Sink : ST_Others;
  }
  if (isa<GuardedValueFlowReturnSite>(CurrSite))
    return ST_Return;
  if (const auto *CS = dyn_cast<GuardedValueFlowCallSite>(CurrSite)) {
    if (isDerefCallSite(CS, Node))
      return ST_Sink;
    if (CS->getCalledFunction() == Node->getParentFunction())
      return ST_Others;
    return ST_Call;
  }

  return ST_Others;
}

void registerNullPointerDereference() {
  static VulnerabilityRegistry<NullPointerDereference> X(
      "gsaf.null-deref",
      "Run path-sensitive null-pointer-dereference checker.", "gsaf.stable");
}

} // namespace gsaf
} // namespace lotus
