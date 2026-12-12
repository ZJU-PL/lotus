#include "Dataflow/Mono/Analyses/Intra/Taint.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Instructions.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/IntraSolver.h"

#include <limits>
#include <vector>

namespace mono {
namespace {

constexpr uint32_t kInvalidIdx = std::numeric_limits<uint32_t>::max();

struct TaintInstInfo {
  enum class Kind : uint8_t { Other, Store, Load, Call };
  Kind InstKind = Kind::Other;
  uint32_t SelfIdx = kInvalidIdx;
  uint32_t PtrIdx = kInvalidIdx;
  uint32_t ValIdx = kInvalidIdx;
  bool IsSource = false;
  bool IsSanitizer = false;
  llvm::SmallVector<uint32_t, 4> OpIdxs;
  llvm::SmallVector<uint32_t, 4> PtrArgIdxs;
};

class FastIntraTaintProblem final
    : public IntraMonoProblem<detail::IndexedBitSetAnalysisTypes> {
public:
  FastIntraTaintProblem(llvm::Function *F, const MonoTaintConfig &Config,
                        std::vector<llvm::Value *> SortedUniverse,
                        llvm::DenseMap<llvm::Instruction *, TaintInstInfo> Info,
                        llvm::SmallVector<uint32_t, 8> SeedArgs)
      : IntraMonoProblem<detail::IndexedBitSetAnalysisTypes>(
            {F}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(SortedUniverse.size()), false)),
        Config(Config), Universe(std::move(SortedUniverse)),
        InfoMap(std::move(Info)), SeedArgIdxs(std::move(SeedArgs)) {}

  mono_container_t normalFlow(llvm::Instruction *Inst,
                              const mono_container_t &In) override {
    auto Out = In;
    if (Inst == nullptr) {
      return Out;
    }
    auto It = InfoMap.find(Inst);
    if (It == InfoMap.end()) {
      return Out;
    }
    const auto &Info = It->second;

    if (Info.InstKind == TaintInstInfo::Kind::Store) {
      if (Info.PtrIdx != kInvalidIdx) {
        if (Info.ValIdx != kInvalidIdx && In.test(Info.ValIdx)) {
          Out.set(Info.PtrIdx);
        } else {
          Out.reset(Info.PtrIdx);
        }
      }
      return Out;
    }

    if (Info.InstKind == TaintInstInfo::Kind::Load) {
      if (Info.SelfIdx != kInvalidIdx && Info.PtrIdx != kInvalidIdx &&
          In.test(Info.PtrIdx)) {
        Out.set(Info.SelfIdx);
      }
      return Out;
    }

    if (Info.InstKind == TaintInstInfo::Kind::Call) {
      if (Info.IsSource) {
        if (Info.SelfIdx != kInvalidIdx) {
          Out.set(Info.SelfIdx);
        }
        if (Config.TaintPointerArgsFromSources) {
          for (uint32_t ArgIdx : Info.PtrArgIdxs) {
            Out.set(ArgIdx);
          }
        }
      }
      if (Info.IsSanitizer && Info.SelfIdx != kInvalidIdx) {
        Out.reset(Info.SelfIdx);
      }
    }

    if (Info.SelfIdx != kInvalidIdx) {
      for (uint32_t OpIdx : Info.OpIdxs) {
        if (In.test(OpIdx)) {
          Out.set(Info.SelfIdx);
          break;
        }
      }
    }
    return Out;
  }

  std::unordered_map<llvm::Instruction *, mono_container_t>
  initialSeeds() override {
    std::unordered_map<llvm::Instruction *, mono_container_t> Seeds;
    auto *F = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (F == nullptr || F->empty()) {
      return Seeds;
    }
    auto &Initial = Seeds[&F->getEntryBlock().front()];
    Initial = bottom();
    for (uint32_t Idx : SeedArgIdxs) {
      Initial.set(Idx);
    }
    return Seeds;
  }

  const std::vector<llvm::Value *> &getUniverse() const { return Universe; }

private:
  const MonoTaintConfig &Config;
  std::vector<llvm::Value *> Universe;
  llvm::DenseMap<llvm::Instruction *, TaintInstInfo> InfoMap;
  llvm::SmallVector<uint32_t, 8> SeedArgIdxs;
};

} // namespace

std::unique_ptr<DataFlowResult>
runIntraMonoTaint(llvm::Function *F, const MonoTaintConfig &Config) {
  if (F == nullptr || F->isDeclaration()) {
    return nullptr;
  }

  std::vector<llvm::Value *> Universe;
  Universe.reserve(F->arg_size() + F->getInstructionCount() * 2u);
  if (Config.SeedEntryArguments) {
    for (auto &Arg : F->args()) {
      Universe.push_back(&Arg);
    }
  }
  for (auto &BB : *F) {
    for (auto &I : BB) {
      if (!I.getType()->isVoidTy()) {
        Universe.push_back(&I);
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        if (Store->getPointerOperand() != nullptr) {
          Universe.push_back(Store->getPointerOperand());
        }
      } else if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (Config.TaintPointerArgsFromSources) {
          for (auto &Arg : Call->args()) {
            if (Arg->getType()->isPointerTy()) {
              Universe.push_back(Arg.get());
            }
          }
        }
      }
    }
  }
  detail::sortAndUniqueValues(Universe);
  const auto ValToIdx = detail::buildValueIndexMap(Universe);
  auto Lookup = [&](const llvm::Value *V) -> uint32_t {
    if (V == nullptr) {
      return kInvalidIdx;
    }
    auto It = ValToIdx.find(V);
    return It == ValToIdx.end() ? kInvalidIdx : It->second;
  };

  llvm::DenseMap<const llvm::Function *, std::pair<bool, bool>> CalleeFlags;
  auto GetFlags = [&](const llvm::Function *Callee) -> std::pair<bool, bool> {
    if (Callee == nullptr) {
      return {false, false};
    }
    auto It = CalleeFlags.find(Callee);
    if (It != CalleeFlags.end()) {
      return It->second;
    }
    const std::string Name = Callee->getName().str();
    std::pair<bool, bool> Flags{Config.SourceFunctions.count(Name) != 0,
                                Config.SanitizerFunctions.count(Name) != 0};
    CalleeFlags.try_emplace(Callee, Flags);
    return Flags;
  };

  llvm::DenseMap<llvm::Instruction *, TaintInstInfo> InfoMap;
  InfoMap.reserve(F->getInstructionCount());
  for (auto &BB : *F) {
    for (auto &I : BB) {
      TaintInstInfo Info;
      if (!I.getType()->isVoidTy()) {
        Info.SelfIdx = Lookup(&I);
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        Info.InstKind = TaintInstInfo::Kind::Store;
        Info.PtrIdx = Lookup(Store->getPointerOperand());
        Info.ValIdx = Lookup(Store->getValueOperand());
      } else if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        Info.InstKind = TaintInstInfo::Kind::Load;
        Info.PtrIdx = Lookup(Load->getPointerOperand());
      } else if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
        Info.InstKind = TaintInstInfo::Kind::Call;
        auto Flags = GetFlags(Call->getCalledFunction());
        Info.IsSource = Flags.first;
        Info.IsSanitizer = Flags.second;
        if (Info.IsSource && Config.TaintPointerArgsFromSources) {
          for (auto &Arg : Call->args()) {
            if (Arg->getType()->isPointerTy()) {
              uint32_t Idx = Lookup(Arg.get());
              if (Idx != kInvalidIdx) {
                Info.PtrArgIdxs.push_back(Idx);
              }
            }
          }
        }
      }
      if (Info.InstKind != TaintInstInfo::Kind::Store &&
          Info.InstKind != TaintInstInfo::Kind::Load &&
          Info.SelfIdx != kInvalidIdx) {
        for (auto &Op : I.operands()) {
          uint32_t OpIdx = Lookup(Op.get());
          if (OpIdx != kInvalidIdx) {
            Info.OpIdxs.push_back(OpIdx);
          }
        }
      }
      InfoMap.try_emplace(&I, std::move(Info));
    }
  }

  llvm::SmallVector<uint32_t, 8> SeedArgs;
  if (Config.SeedEntryArguments) {
    for (auto &Arg : F->args()) {
      uint32_t Idx = Lookup(&Arg);
      if (Idx != kInvalidIdx) {
        SeedArgs.push_back(Idx);
      }
    }
  }

  FastIntraTaintProblem Problem(F, Config, std::move(Universe),
                                std::move(InfoMap), std::move(SeedArgs));
  IntraMonoSolver<detail::IndexedBitSetAnalysisTypes> Solver(Problem);
  Solver.solve();

  const auto &SortedUniverse = Problem.getUniverse();
  auto Result = std::make_unique<DataFlowResult>();
  for (auto &BB : *F) {
    for (auto &I : BB) {
      detail::bitVectorToValueSet(Solver.getInResultsAt(&I), SortedUniverse,
                                  Result->IN(&I));
      detail::bitVectorToValueSet(Solver.getOutResultsAt(&I), SortedUniverse,
                                  Result->OUT(&I));
    }
  }
  return Result;
}

} // namespace mono
