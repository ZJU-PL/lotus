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

bool isDirectCalleeOperand(const GuardedValueFlowCallSite *CS,
                           const GuardedValueFlowNode *Node) {
  if (!CS || !Node)
    return false;
  const auto *CB = dyn_cast_or_null<CallBase>(CS->getInstruction());
  return CB && !CB->getCalledFunction() && !CS->isCommonInput(Node) &&
         Node->getLLVMValue() == CB->getCalledOperand();
}

} // namespace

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

  const ReportTemplate *getReportTemplate() const override {
    static const ReportTemplate Template = [] {
      ReportTemplate T;
      T.BugTitle = "Use of Uninitialized Variable";
      T.CWE = "CWE-457";
      T.ValueCondition = "is undefined";
      T.SkipLiteralValueText = "undef";
      T.SkipUndefDesc = true;
      T.SkipConstantPointerNull = true;
      T.QualifyPhiSteps = true;
      T.FallbackOnCompareOrEmpty = true;
      return T;
    }();
    return &Template;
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
