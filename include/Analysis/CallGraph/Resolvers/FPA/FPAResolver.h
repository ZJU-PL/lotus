//===-- Analysis/CallGraph/Resolvers/FPA/FPAResolver.h --------------------===//
//
// Unified Resolver adapter for FPA function pointer analyses
// (FLTA, MLTA, MLTADF, KELP).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Analysis/CallGraph/CallGraph.h"
#include "Analysis/CallGraph/Resolver.h"
#include "Analysis/CallGraph/Resolvers/FPA/Common.h"

#include <memory>
#include <string>

namespace lotus {

/// Resolver adapter that drives one of the FPA function-pointer passes
/// (FLTA, MLTA, MLTADF, KELP) through the unified lotus::Resolver interface.
class FPAResolver : public Resolver {
public:
  FPAResolver(const llvm::Module *M, const LLVMVFTableProvider *VTP,
              CallGraphAnalysisType Algorithm = CallGraphAnalysisType::MLTA,
              fpa::FPAConfig Config = {});
  ~FPAResolver() override;

  void resolveVirtualCall(FunctionSetTy &PossibleTargets,
                          const llvm::CallBase *CallSite) override;

  void resolveFunctionPointer(FunctionSetTy &PossibleTargets,
                              const llvm::CallBase *CallSite) override;

  [[nodiscard]] std::string str() const override;

  [[nodiscard]] const fpa::GlobalContext &getContext() const;

private:
  void ensureInitialized();

  CallGraphAnalysisType Algorithm;
  fpa::FPAConfig Config;
  std::unique_ptr<fpa::GlobalContext> GlobalCtx;
  bool Initialized = false;
};

} // namespace lotus
