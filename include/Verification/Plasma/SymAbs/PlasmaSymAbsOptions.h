//===-- Verification/Plasma/SymAbs/PlasmaSymAbsOptions.h ----------------------===//
//
// Configuration options for Plasma + SymAbsAI-backed domain.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/EngineKind.h"
#include "Verification/Plasma/Support/PlasmaLogger.h"

#include <cstddef>
#include <limits>
#include <memory>
#include <string>

namespace llvm {
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;

namespace plasma {

struct PlasmaSymAbsOptions {
  /// SymAbsAI domain specification string.
  ///
  /// Examples (domain names come from SymAbsAI registrations):
  /// - "Interval"
  /// - "Zones"
  /// - "Interval, Zones"
  std::string abstractDomain = "Interval";

  /// SymAbsAI analyzer variant to use.
  /// Supported values include "UnilateralAnalyzer", "BilateralAnalyzer",
  /// "OMTAnalyzer".
  std::string analyzerVariant = "UnilateralAnalyzer";

  /// Whether to recursively analyze callees when encoding call semantics in
  /// single-function helpers (`analyzeSymAbsTo*`). Defaults to false
  /// (intraprocedural, matching CLAM & Native Plasma).
  bool recursive = false;

  /// Explicit fixpoint engine strategy for SymAbs ICFG helpers.
  PlasmaEngineKind engine = PlasmaEngineKind::Regex;

  /// Functional interprocedural summary caching and CLAM-aligned defaults.
  std::size_t maxCallCacheEntries = std::numeric_limits<std::size_t>::max();
  bool analyzeRecursiveFunctions = false;
  unsigned loopWidenDelay = 2;
  bool enableNarrowing = true;
  unsigned narrowingIterations = 2;

  /// Validate that the analyzed LLVM IR is within a well-defined supported
  /// subset (suitable for C/C++ bitcode after "taming" passes).
  ///
  /// When enabled, unsupported constructs cause `analyzeSymAbs*()` to throw
  /// `std::invalid_argument` with a diagnostic listing the first issues found.
  bool validateLlvmSubset = true;

  /// Allow IEEE double-precision floating-point (`double`) values/ops.
  ///
  /// Note: `float` and FP trunc/ext are currently not supported.
  bool allowDouble = false;

  /// When true, represent all instructions (including unnamed SSA values) so
  /// that the final invariant shows variables like loop indices and
  /// accumulators (e.g. i, s). When false, only named values from the
  /// ValueSymbolTable are represented (e.g. parameters and named temps).
  bool representAllInstructions = false;

  /// Delay before first widening in the SMT strongest-consequence loop.
  /// Higher values allow more models to be joined before widening, often
  /// yielding non-top intervals. Set to -1 to use SymAbsAI default.
  int wideningDelay = -1;

  /// Frequency of widening after the delay. Set to -1 to use default.
  int wideningFrequency = -1;

  /// Per-query Z3 solver timeout in milliseconds (<= 0 disables timeout).
  int solverTimeoutMs = 1000;

  /// Max number of live per-fragment incremental Z3 solvers in
  /// UnilateralAnalyzer LRU cache (0 disables caching).
  int transfCacheSize = 16;

  /// Alias analysis backend for region memory ("seadsa", "seadsa-ci",
  /// "sparrow", "sparrow-1cfa", "sparrow-2cfa", "dyck", or "off").
  std::string aliasAnalysis = "seadsa-ci";

  /// Enable partitioned RegionModel in SymAbsAI configuration.
  bool useRegionModel = false;

  /// Optional precomputed alias analysis to reuse instead of rebuilding.
  std::shared_ptr<lotus::AliasAnalysisWrapper> precomputedAliasAnalysis;

  /// When non-null, progress messages are written here during analysis.
  /// Also configures PlasmaLogger output when provided.
  llvm::raw_ostream *progressStream = nullptr;

  /// Log verbosity. When progressStream is set, defaults to Progress.
  /// Use PlasmaLogger::setLevel/setOutputStream for finer control.
  PlasmaLogLevel logLevel = PlasmaLogLevel::None;
};

} // namespace plasma
} // namespace lotus

