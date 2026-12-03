//===-- Verification/Plasma/PropertyChecker.h -------------------------------===//
//
// Assertion and runtime/memory-safety property checker for Plasma.
//
// Runs Plasma fixpoint interpretation (intraprocedural DagInterpreter or
// interprocedural IcfgInterpreter, over native domains compounded with
// NonZeroDomain or over PlasmaSymAbsDomain) to collect entry states at blocks
// containing check sites, then steps each block linearly without inflating the
// CFG / RegexDAG.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/EngineKind.h"
#include "Verification/Plasma/Support/PlasmaLogger.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsOptions.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace llvm {
class Function;
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;

namespace plasma {

using PropertyKind = symabs_ai::PropertyKind;
using PropertyVerdict = symabs_ai::PropertyVerdict;
using PropertyCheckFinding = symabs_ai::PropertyCheckFinding;
using PropertyKindCounts = symabs_ai::PropertyKindCounts;
using PropertyCheckReport = symabs_ai::PropertyCheckReport;

inline const char *propertyKindName(PropertyKind kind) {
  return symabs_ai::propertyKindName(kind);
}

inline const char *propertyVerdictName(PropertyVerdict verdict) {
  return symabs_ai::propertyVerdictName(verdict);
}

inline bool parsePlasmaPropertySpecs(llvm::StringRef spec,
                                   std::vector<PropertyKind> &out,
                                   std::string &errorMsg) {
  return symabs_ai::parseSymAbsPropertySpecs(spec, out, errorMsg);
}

inline PlasmaSymAbsOptions defaultPropertySymAbsOptions() {
  PlasmaSymAbsOptions opts;
  opts.representAllInstructions = true;
  opts.useRegionModel = true;
  return opts;
}

struct PlasmaPropertyOptions {
  /// Native: "Interval", "Octagon", "PackedOctagon", "Zone", "PackedZone",
  /// "Wrapped", "SplitWrapped" / "SplitWrappedInterval", "KnownBits" / "TNum",
  /// "Congruence", "Gauge", "IntervalCongruence", "WrappedCongruence",
  /// "SplitWrappedCongruence", "SplitWrappedKnownBits", "OctagonCongruence",
  /// "OctagonSplitWrapped", "OctagonSplitWrappedKnownBits",
  /// "PackedOctagonSplitWrapped", "PackedOctagonSplitWrappedKnownBits",
  /// "ZoneCongruence", "ZoneSplitWrapped", "ZoneSplitWrappedKnownBits",
  /// "PackedZoneSplitWrapped", "PackedZoneSplitWrappedKnownBits",
  /// "GaugeCongruence", "GaugeSplitWrapped", "Sign", "SignExplicitValue",
  /// "TermSplitWrapped", "PartitionedInterval", "PartitionedSplitWrapped",
  /// "MemoryPackedOctagon", "MemoryPackedZone", "Uninitialized", "Lifetime",
  /// "Eq", "ExplicitValue".
  /// With useSymAbs=true: comma-separated SymAbsAI domains (e.g. "Interval").
  std::string abstractDomain = "Interval";
  std::string aliasAnalysis = "seadsa-ci";
  PlasmaEngineKind engine = PlasmaEngineKind::Regex;
  bool useSymAbs = false;
  bool interprocedural = false;
  unsigned loopWidenDelay = 2;
  bool enableNarrowing = true;
  unsigned narrowingIterations = 2;
  bool useLoopThresholds = true;
  bool enableBackwardRefinement = false;
  unsigned backwardRefinementDepth = 4;
  bool enableContextDiagnosis = false;
  unsigned contextDiagnosisDepth = 2;
  unsigned contextDiagnosisMaxContexts = 8;
  unsigned contextDiagnosisMaxBlocks = 64;
  std::size_t maxCallCacheEntries = std::numeric_limits<std::size_t>::max();
  /// Precise recursive summaries are opt-in, matching CLAM's default.
  bool analyzeRecursiveFunctions = false;
  PlasmaLogLevel logLevel = PlasmaLogLevel::None;
  /// Optional precomputed alias analysis to reuse instead of rebuilding.
  std::shared_ptr<lotus::AliasAnalysisWrapper> precomputedAliasAnalysis;
  PlasmaSymAbsOptions symAbsOptions = defaultPropertySymAbsOptions();

  /// Capacity limits for relational and trace-partitioning domains.
  std::size_t maxRelationalVars = 512;
  std::size_t maxPackSize = 128;
  std::size_t maxPartitions = 32;
  std::size_t maxPartitionKeyVars = 8;
};

/// Run intraprocedural (or interprocedural when options.interprocedural is set
/// starting from \p F) property checks over \p F.
PropertyCheckReport analyzeFunctionProperties(
    const llvm::Module &M, const llvm::Function &F,
    llvm::ArrayRef<PropertyKind> properties,
    const PlasmaPropertyOptions &options = {});

/// Run interprocedural property checks starting from \p entryFunctions.
/// When \p filterFunction is non-null, only sites within \p filterFunction
/// (under the interprocedural calling context from \p entryFunctions) are
/// checked and reported; otherwise all reachable defined functions are checked.
PropertyCheckReport analyzeInterproceduralProperties(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    llvm::ArrayRef<PropertyKind> properties,
    const PlasmaPropertyOptions &options = {},
    const llvm::Function *filterFunction = nullptr);

} // namespace plasma
} // namespace lotus
