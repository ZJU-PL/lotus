//===-- Analysis/CallGraph/Resolvers/FPA/FPAResolver.cpp ------------------===//
//
// Unified Resolver adapter for FPA function pointer analyses
// (FLTA, MLTA, MLTADF, KELP).
//
//===----------------------------------------------------------------------===//

#include "Analysis/CallGraph/Resolvers/FPA/FPAResolver.h"

#include "Analysis/CallGraph/Resolvers/FPA/FLTAPass.h"
#include "Analysis/CallGraph/Resolvers/FPA/KELPPass.h"
#include "Analysis/CallGraph/Resolvers/FPA/MLTADFPass.h"
#include "Analysis/CallGraph/Resolvers/FPA/MLTAPass.h"

#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ErrorHandling.h"

namespace lotus {

FPAResolver::FPAResolver(const llvm::Module *M, const LLVMVFTableProvider *VTP,
                         CallGraphAnalysisType Algorithm, fpa::FPAConfig Config)
    : Resolver(M, VTP), Algorithm(Algorithm), Config(Config),
      GlobalCtx(std::make_unique<fpa::GlobalContext>()) {
  GlobalCtx->Config = Config;
}

FPAResolver::~FPAResolver() = default;

void FPAResolver::ensureInitialized() {
  if (Initialized)
    return;
  Initialized = true;
  if (!M)
    return;

  auto *MutableM = const_cast<llvm::Module *>(M);
  fpa::ModuleList Modules = {{MutableM, MutableM->getName()}};
  GlobalCtx->Modules = Modules;
  GlobalCtx->ModuleMaps.insert({MutableM, MutableM->getName()});

  std::unique_ptr<fpa::CallGraphPass> Pass;
  switch (Algorithm) {
  case CallGraphAnalysisType::FLTA:
    Pass = std::make_unique<fpa::FLTAPass>(GlobalCtx.get());
    break;
  case CallGraphAnalysisType::MLTA:
    Pass = std::make_unique<fpa::MLTAPass>(GlobalCtx.get());
    break;
  case CallGraphAnalysisType::MLTADF:
    Pass = std::make_unique<fpa::MLTADFPass>(GlobalCtx.get());
    break;
  case CallGraphAnalysisType::KELP:
    Pass = std::make_unique<fpa::KELPPass>(GlobalCtx.get());
    break;
  default:
    llvm::report_fatal_error("Invalid FPA algorithm for FPAResolver");
  }
  Pass->run(Modules);
}

void FPAResolver::resolveVirtualCall(FunctionSetTy &PossibleTargets,
                                     const llvm::CallBase *CallSite) {
  resolveFunctionPointer(PossibleTargets, CallSite);
}

void FPAResolver::resolveFunctionPointer(FunctionSetTy &PossibleTargets,
                                         const llvm::CallBase *CallSite) {
  ensureInitialized();
  const auto *CI = llvm::dyn_cast_or_null<llvm::CallInst>(CallSite);
  if (!CI) {
    Resolver::resolveFunctionPointer(PossibleTargets, CallSite);
    return;
  }
  auto It = GlobalCtx->Callees.find(const_cast<llvm::CallInst *>(CI));
  if (It == GlobalCtx->Callees.end())
    return;
  for (llvm::Function *F : It->second) {
    if (F)
      PossibleTargets.insert(F);
  }
}

std::string FPAResolver::str() const { return toString(Algorithm); }

const fpa::GlobalContext &FPAResolver::getContext() const {
  return *GlobalCtx;
}

} // namespace lotus
