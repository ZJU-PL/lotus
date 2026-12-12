#include "Dataflow/Mono/Analyses/Intra/FullConstantPropagation.h"

#include "../DenseConstantPropHelper.h"
#include "../InternalHelpers.h"

#include <memory>
#include <unordered_map>

using namespace llvm;

namespace mono {
namespace {

FullConstantPropagationState
materializeFullCPState(const detail::DenseCPState &State,
                       const detail::DenseCPContext &Ctx) {
  FullConstantPropagationState Out;
  if (State.Unreachable) {
    Out.Unreachable = true;
    return Out;
  }
  Out.Unreachable = false;
  size_t Present = 0;
  for (uint8_t T : State.Tags) {
    if (T != static_cast<uint8_t>(detail::CPTag::Absent)) {
      ++Present;
    }
  }
  Out.Values.reserve(Present);
  for (uint32_t I = 0; I < static_cast<uint32_t>(Ctx.Keys.size()); ++I) {
    const auto T = State.getTag(I);
    if (T == detail::CPTag::Absent) {
      continue;
    }
    FullConstantTag OutTag = FullConstantTag::Top;
    if (T == detail::CPTag::Const) {
      OutTag = FullConstantTag::Const;
    } else if (T == detail::CPTag::Bottom) {
      OutTag = FullConstantTag::Bottom;
    }
    Out.Values.emplace(Ctx.Keys[I], FullConstantValue{OutTag, State.Consts[I]});
  }
  return Out;
}

} // namespace

std::unordered_map<Instruction *, FullConstantPropagationState>
runIntraMonoFullConstantPropagation(Function *F) {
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
  detail::DenseCPProblem<false, false> Problem(F, AA, std::move(Ctx));
  IntraMonoSolver<detail::DenseCPAnalysisTypes> Solver(Problem);
  Solver.solve();

  const auto &SolvedCtx = Problem.getContext();
  std::unordered_map<Instruction *, FullConstantPropagationState> Result;
  Result.reserve(detail::estimateInstructionCount(*F));
  for (auto &BB : *F) {
    for (auto &I : BB) {
      Result.emplace(
          &I, materializeFullCPState(Solver.getInResultsAt(&I), SolvedCtx));
    }
  }
  return Result;
}

} // namespace mono
