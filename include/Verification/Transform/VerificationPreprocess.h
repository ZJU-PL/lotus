//===-- Verification/Transform/VerificationPreprocess.h -------------------===//
//
// Canonical LLVM IR preprocessing pipeline for Plasma and SymAbsAI verification.
//
// Runs enabled-by-default IR normalization (optnone stripping, mem2reg,
// llvm.global_ctors/dtors lowering, ConstantExpr lowering, GEP merging,
// aggregate extract/insertvalue lowering, loop canonicalization, unreachable
// block removal, and closed SeaDsa indirect-call devirtualization).
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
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
/// When \p outReusableAA is non-null and Sea-DSA is constructed for the
/// requested Sea-DSA variant, stores that initialized AliasAnalysisWrapper so
/// downstream analyses can reuse it without re-running Sea-DSA.
/// Returns true if \p M was modified.
bool preprocessVerificationModule(
    llvm::Module &M, const VerificationPreprocessOptions &opts = {},
    lotus::AliasAnalysisWrapper *AA = nullptr,
    std::shared_ptr<lotus::AliasAnalysisWrapper> *outReusableAA = nullptr);

} // namespace transform
} // namespace verification
} // namespace lotus
