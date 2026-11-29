//===-- Verification/Transform/VerificationPreprocess.h -------------------===//
//
// Canonical LLVM IR preprocessing pipeline for Sifa and SymAbsAI verification.
//
// Runs enabled-by-default IR normalization (optnone stripping, mem2reg,
// llvm.global_ctors/dtors lowering, ConstantExpr lowering, GEP merging,
// aggregate extract/insertvalue lowering, loop canonicalization, unreachable
// block removal, and closed SeaDsa indirect-call devirtualization).
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

namespace llvm {
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;

namespace verification {
namespace transform {

struct VerificationPreprocessOptions {
  bool enable = true;
  bool stripOptNone = true;
  bool promoteMem2Reg = true;
  bool simplifyLoops = true;
  bool lowerCtorsDtors = true;
  bool lowerConstantExprs = true;
  bool mergeGEPs = true;
  bool simplifyAggregates = true;
  bool removeUnreachableBlocks = true;
  bool devirtualize = true;
  bool peelLoops = false;
  bool lowerUnsignedICmp = false;
  unsigned maxDevirtTargets = 16;
  std::string aliasAnalysis = "seadsa-ci";
};

/// Run the verification IR preprocessing pipeline on \p M.
/// Returns true if \p M was modified.
bool preprocessVerificationModule(llvm::Module &M,
                                  const VerificationPreprocessOptions &opts = {},
                                  lotus::AliasAnalysisWrapper *AA = nullptr);

} // namespace transform
} // namespace verification
} // namespace lotus
