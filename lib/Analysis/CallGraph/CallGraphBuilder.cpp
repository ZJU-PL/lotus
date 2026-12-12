#include "Analysis/CallGraph/CallGraphBuilder.h"
#include "Analysis/CFG/ExternCallbackModel.h"
#include "Analysis/CFG/GlobalCtorsDtorsModel.h"
#include "Analysis/CallGraph/Resolver.h"
#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"
#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

namespace lotus {

namespace {

bool needsTypeHierarchyAndVTables(CallGraphAnalysisType CGType) {
  switch (CGType) {
  case CallGraphAnalysisType::CHA:
  case CallGraphAnalysisType::RTA:
  case CallGraphAnalysisType::VTA:
  case CallGraphAnalysisType::OTF:
    return true;
  case CallGraphAnalysisType::NORESOLVE:
  case CallGraphAnalysisType::FLTA:
  case CallGraphAnalysisType::MLTA:
  case CallGraphAnalysisType::MLTADF:
  case CallGraphAnalysisType::KELP:
  case CallGraphAnalysisType::Invalid:
    return false;
  }
  return false;
}

} // namespace

std::vector<const llvm::Function *>
getEntryPoints(const llvm::Module &M,
               llvm::ArrayRef<std::string> EntryPointNames) {
  std::vector<const llvm::Function *> EntryPoints;

  for (const auto &Name : EntryPointNames) {
    if (const auto *F = M.getFunction(Name)) {
      if (!F->isDeclaration()) {
        EntryPoints.push_back(F);
      }
    }
  }

  if (EntryPoints.empty()) {
    for (const auto &F : M) {
      if (!F.isDeclaration() && F.hasExternalLinkage()) {
        EntryPoints.push_back(&F);
      }
    }
  }

  return EntryPoints;
}

CallGraph buildCallGraph(const llvm::Module &M, Resolver &Res,
                         llvm::ArrayRef<const llvm::Function *> EntryPoints) {
  CallGraph CG;
  llvm::DenseSet<const llvm::Function *> VisitedFunctions;
  llvm::SmallVector<const llvm::Function *, 16> Worklist;
  llvm::DenseMap<const llvm::CallBase *, unsigned> IndirectCalls;

  for (const auto *F : EntryPoints) {
    if (F && !F->isDeclaration()) {
      Worklist.push_back(F);
      VisitedFunctions.insert(F);
    }
  }

  auto ResolveAndAddDynamic = [&](const llvm::CallBase *Call) -> bool {
    auto Targets = Res.resolveIndirectCall(Call);
    auto &PrevCount = IndirectCalls[Call];
    bool Changed = Targets.size() > PrevCount;
    PrevCount = Targets.size();

    Res.handlePossibleTargets(Call, Targets);

    for (const auto *Target : Targets) {
      CG.addCallEdge(Call, Target);
      if (!Target->isDeclaration() &&
          VisitedFunctions.insert(Target).second) {
        Worklist.push_back(Target);
        Changed = true;
      }
    }
    return Changed;
  };

  bool RequiresFixpoint = Res.mutatesHelperAnalysisInformation();
  bool FixpointReached = true;

  do {
    FixpointReached = true;
    while (!Worklist.empty()) {
      const auto *F = Worklist.pop_back_val();

      for (const auto &I : llvm::instructions(F)) {
        const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!Call) {
          continue;
        }

        const auto *DirectCallee = llvm::dyn_cast_or_null<llvm::Function>(
            Call->getCalledOperand()->stripPointerCastsAndAliases());

        if (DirectCallee) {
          CG.addCallEdge(Call, DirectCallee);
          if (RequiresFixpoint) {
            Resolver::FunctionSetTy DirectSet{DirectCallee};
            Res.handlePossibleTargets(Call, DirectSet);
          }
          if (!DirectCallee->isDeclaration() &&
              VisitedFunctions.insert(DirectCallee).second) {
            Worklist.push_back(DirectCallee);
            FixpointReached = false;
          }
        } else {
          if (ResolveAndAddDynamic(Call)) {
            FixpointReached = false;
          }
        }
      }
    }

    if (RequiresFixpoint) {
      for (auto [Call, _] : IndirectCalls) {
        if (ResolveAndAddDynamic(Call)) {
          FixpointReached = false;
        }
      }
    }
  } while (!FixpointReached && RequiresFixpoint);

  return CG;
}

CallGraph buildCallGraph(const llvm::Module &M, Resolver &Res,
                         llvm::ArrayRef<std::string> EntryPointNames) {
  auto EntryPoints = getEntryPoints(M, EntryPointNames);
  return buildCallGraph(M, Res, EntryPoints);
}

CallGraph buildCallGraph(const llvm::Module &M, CallGraphAnalysisType CGType,
                         llvm::ArrayRef<std::string> EntryPointNames,
                         const DIBasedTypeHierarchy *TH,
                         const LLVMVFTableProvider *VTP) {
  std::unique_ptr<LLVMVFTableProvider> OwnedVTP;
  std::unique_ptr<DIBasedTypeHierarchy> OwnedTH;
  if (needsTypeHierarchyAndVTables(CGType)) {
    std::unique_ptr<llvm::DebugInfoFinder> SharedDIF;
    if (!VTP || !TH) {
      SharedDIF = std::make_unique<llvm::DebugInfoFinder>();
      SharedDIF->processModule(M);
    }
    if (!VTP) {
      OwnedVTP = std::make_unique<LLVMVFTableProvider>(M, *SharedDIF);
      VTP = OwnedVTP.get();
    }
    if (!TH) {
      OwnedTH = std::make_unique<DIBasedTypeHierarchy>(M, *SharedDIF);
      TH = OwnedTH.get();
    }
  } else {
    // NORESOLVE and FPA algorithms do not require DIBasedTypeHierarchy or
    // LLVMVFTableProvider; passing nullptr avoids unnecessary DebugInfoFinder
    // scans and virtual-call debug-info extraction.
    VTP = nullptr;
    TH = nullptr;
  }

  auto Res = Resolver::create(CGType, &M, VTP, TH);
  return buildCallGraph(M, *Res, EntryPointNames);
}

CallGraph buildCallGraphWithModels(
    llvm::Module &M, CallGraphAnalysisType CGType,
    llvm::ArrayRef<std::string> EntryPointNames,
    bool IncludeGlobalCtorsDtors,
    bool RewriteExternCallbacks) {
  if (RewriteExternCallbacks) {
    ExternCallbackModel::rewriteCalls(M);
  }

  std::vector<const llvm::Function *> Roots;
  if (IncludeGlobalCtorsDtors) {
    if (auto *GlobalModelFn =
            GlobalCtorsDtorsModel::buildModel(M, EntryPointNames)) {
      Roots.push_back(GlobalModelFn);
    }
  }

  if (Roots.empty()) {
    Roots = getEntryPoints(M, EntryPointNames);
  }

  std::unique_ptr<LLVMVFTableProvider> OwnedVTP;
  std::unique_ptr<DIBasedTypeHierarchy> OwnedTH;
  if (needsTypeHierarchyAndVTables(CGType)) {
    llvm::DebugInfoFinder SharedDIF;
    SharedDIF.processModule(M);
    OwnedVTP = std::make_unique<LLVMVFTableProvider>(M, SharedDIF);
    OwnedTH = std::make_unique<DIBasedTypeHierarchy>(M, SharedDIF);
  }
  auto Res = Resolver::create(CGType, &M, OwnedVTP.get(), OwnedTH.get());
  return buildCallGraph(M, *Res, Roots);
}

} // namespace lotus
