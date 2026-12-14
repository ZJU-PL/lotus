#include "Checker/GSAF/Support/NormalizeIR.h"

#include "Transform/LowerConstantExpr.h"
#include "Transform/LowerSelect.h"
#include "Transform/RemoveDeadBlock.h"
#include "Transform/RemoveUnreachableBlocks.h"
#include "Transform/SimplifyExtractValue.h"
#include "Transform/SimplifyInsertValue.h"
#include "Transform/UnrollVectors.h"

#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/Error.h>
#include <llvm/Transforms/Scalar/DCE.h>
#include <llvm/Transforms/Scalar/LowerAtomic.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/LowerInvoke.h>
#include <llvm/Transforms/Utils/LowerSwitch.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>

using namespace llvm;

namespace lotus::gsaf {

bool normalizeModuleForGSAF(Module &module) {
  if (!module.isMaterialized()) {
    if (Error err = module.materializeAll()) {
      consumeError(std::move(err));
      return false;
    }
  }

  bool modified = false;
  for (Function &function : module) {
    if (function.isDeclaration())
      continue;
    if (function.hasFnAttribute(Attribute::OptimizeNone)) {
      function.removeFnAttr(Attribute::OptimizeNone);
      modified = true;
    }
  }

  PassBuilder PB;
  LoopAnalysisManager LAM;
  FunctionAnalysisManager FAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;

  PB.registerModuleAnalyses(MAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  FunctionPassManager PreLowerFPM;
  PreLowerFPM.addPass(LowerInvokePass());
  PreLowerFPM.addPass(LowerAtomicPass());
  PreLowerFPM.addPass(
      SimplifyCFGPass(SimplifyCFGOptions().setFoldTwoEntryPHINode(false)));
  PreLowerFPM.addPass(LowerSwitchPass());
  PreLowerFPM.addPass(RemoveUnreachableBlocksPass());
  PreLowerFPM.addPass(PromotePass());

  FunctionPassManager PostLowerFPM;
  PostLowerFPM.addPass(UnrollVectorsPass());
  PostLowerFPM.addPass(DCEPass());

  ModulePassManager MPM;
  MPM.addPass(createModuleToFunctionPassAdaptor(std::move(PreLowerFPM)));
  MPM.addPass(LowerConstantExprPass());
  MPM.addPass(LowerSelectPass());
  MPM.addPass(SimplifyIV());
  MPM.addPass(SimplifyEV());
  MPM.addPass(createModuleToFunctionPassAdaptor(std::move(PostLowerFPM)));
  MPM.addPass(RemoveDeadBlockPass());

  PreservedAnalyses PA = MPM.run(module, MAM);
  if (!PA.areAllPreserved())
    modified = true;

  return modified;
}

} // namespace lotus::gsaf
