/** @file CheckerContext.h @brief Per-module checker context providing analysis-wide dependencies. */
#pragma once

namespace llvm {
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
} // namespace lotus

namespace lotus::checker {

struct CheckerContext {
  llvm::Module &module;
  lotus::AliasAnalysisWrapper *alias_analysis = nullptr;
};

} // namespace lotus::checker
