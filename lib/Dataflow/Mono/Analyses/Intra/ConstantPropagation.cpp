/*
 *
 * Author: rainoftime
 */
#include "Dataflow/Mono/Analyses/Intra/ConstantPropagation.h"

#include "../DenseConstantPropHelper.h"
#include "../InternalHelpers.h"

#include <memory>
#include <unordered_map>

using namespace llvm;

namespace mono {
namespace {

ConstantPropagationMap materializeCPState(const detail::DenseCPState &State,
                                          const detail::DenseCPContext &Ctx) {
  if (State.Unreachable) {
    return ConstantPropagationMap{
        {nullptr, ConstantPropagationValue{ConstantPropagationTag::Bottom, 0}}};
  }
  ConstantPropagationMap Map;
  size_t Present = 0;
  for (uint8_t T : State.Tags) {
    if (T != static_cast<uint8_t>(detail::CPTag::Absent)) {
      ++Present;
    }
  }
  Map.reserve(Present);
  for (uint32_t I = 0; I < static_cast<uint32_t>(Ctx.Keys.size()); ++I) {
    const auto T = State.getTag(I);
    if (T == detail::CPTag::Absent) {
      continue;
    }
    ConstantPropagationTag OutTag = ConstantPropagationTag::Top;
    if (T == detail::CPTag::Const) {
      OutTag = ConstantPropagationTag::Const;
    } else if (T == detail::CPTag::Bottom) {
      OutTag = ConstantPropagationTag::Bottom;
    }
    Map.emplace(Ctx.Keys[I], ConstantPropagationValue{OutTag, State.Consts[I]});
  }
  return Map;
}

} // namespace

std::unordered_map<llvm::Instruction *, ConstantPropagationMap>
runIntraMonoConstantPropagation(llvm::Function *F,
                                const DebugConfig &DebugCfg) {
  if (F == nullptr || F->isDeclaration()) {
    return {};
  }

  std::shared_ptr<detail::SharedAliasState> AliasState;
  if (detail::functionNeedsCPAliasAnalysis(*F)) {
    AliasState = detail::getOrCreateSharedDyckAAState(F);
  }
  auto *AA = AliasState ? AliasState->Wrapper.get() : nullptr;
  auto *Memo = AliasState ? &AliasState->Memo : nullptr;
  auto Ctx = detail::buildDenseCPContext(F, AA, Memo);
  detail::DenseCPProblem<true, true> Problem(F, AA, std::move(Ctx));
  IntraMonoSolver<detail::DenseCPAnalysisTypes> Solver(Problem);
  Solver.setDebugConfig(DebugCfg);
  Solver.solve();

  const auto &SolvedCtx = Problem.getContext();
  std::unordered_map<llvm::Instruction *, ConstantPropagationMap> Result;
  Result.reserve(detail::estimateInstructionCount(*F));
  for (auto &BB : *F) {
    for (auto &I : BB) {
      Result.emplace(&I,
                     materializeCPState(Solver.getInResultsAt(&I), SolvedCtx));
    }
  }
  return Result;
}

} // namespace mono
