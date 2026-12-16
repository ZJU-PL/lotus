/// Unified wrapper for alias analysis - supports multiple AA backends
#pragma once

#include "Alias/Infrastructure/AliasAnalysisWrapper/AAConfig.h"
#include "Alias/Infrastructure/AliasAnalysisWrapper/BuildConfig.h"

#include <memory>
#include <string>
#include <vector>

#include <llvm/Analysis/AliasAnalysis.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>

class AndersenAAResult;
class DyckAliasAnalysis;
class AllocAA;

namespace llvm {
class CFLAndersAAResult;
class CFLSteensAAResult;
} // namespace llvm

namespace seadsa {
class AllocWrapInfo;
class CompleteCallGraphAnalysis;
class DsaLibFuncInfo;
class GlobalAnalysis;
class SeaDsaAAResult;
} // namespace seadsa

namespace UnderApprox {
class UnderApproxAA;
} // namespace UnderApprox

namespace tpa {
class SemiSparsePointerAnalysis;
class SemiSparseProgram;
} // namespace tpa

namespace lotus {
namespace alias {
class AliasSpecManager;
} // namespace alias
namespace analysis {
class FlowDDA;
using DemandDrivenAA = FlowDDA;
} // namespace analysis
namespace cclyzer {
class CclyzerAA;
} // namespace cclyzer
} // namespace lotus

namespace lotus {

class AliasAnalysisWrapper {
public:
  /**
   * @brief Construct an AliasAnalysisWrapper with an explicit configuration
   *
   * @param M The LLVM module to analyze
   * @param config The alias analysis configuration - MUST be explicitly
   * specified. Use AAConfig factory methods like SparrowAA_NoCtx(), TPA_1CFA(),
   * etc.
   *
   * @note Users MUST explicitly specify which analysis to use. There is no
   * default. This ensures users are aware of what analysis is running and its
   * implications.
   *
   * @example
   * ```cpp
   * // Explicit specification required
   * AliasAnalysisWrapper wrapper(M, AAConfig::SparrowAA_NoCtx());
   * AliasAnalysisWrapper wrapper2(M, AAConfig::TPA_1CFA());
   * ```
   */
  AliasAnalysisWrapper(llvm::Module &M, const AAConfig &config);
  ~AliasAnalysisWrapper();

  llvm::AliasResult query(const llvm::Value *v1, const llvm::Value *v2);
  llvm::AliasResult query(const llvm::MemoryLocation &loc1,
                          const llvm::MemoryLocation &loc2);

  bool mayAlias(const llvm::Value *v1, const llvm::Value *v2);
  bool mustAlias(const llvm::Value *v1, const llvm::Value *v2);
  bool mayNull(const llvm::Value *v);

  bool getPointsToSet(const llvm::Value *ptr,
                      std::vector<const llvm::Value *> &ptsSet);
  /// Get points-to set size only (for metrics). Supported by SparrowAA, TPA,
  /// and DDA.
  bool getPointsToSetSize(const llvm::Value *ptr, size_t &outSize);
  /// Get possible callees for a call (direct or indirect). Supported by
  /// SparrowAA, DyckAA, and TPA.
  void getIndirectCallTargets(llvm::CallBase *call,
                              std::vector<const llvm::Function *> &targets);
  bool getAliasSet(const llvm::Value *v,
                   std::vector<const llvm::Value *> &aliasSet);

  /**
   * @brief Get the configuration used by this wrapper
   *
   * Returns a const reference to the AAConfig that was used to initialize
   * this wrapper. This allows clients to inspect the configuration settings
   * (implementation, context sensitivity, k-limit, etc.).
   *
   * @return Const reference to the configuration
   */
  const AAConfig &getConfig() const { return _config; }

  /**
   * @brief Check if the wrapper is initialized and ready for queries
   *
   * Returns true if the alias analysis backend was successfully initialized,
   * false otherwise. If false, all queries will return conservative (MayAlias)
   * results.
   *
   * @return true if initialized and ready, false otherwise
   *
   * @note Always check this before performing expensive operations that
   *       depend on alias analysis results
   */
  bool isInitialized() const { return _initialized; }

  /// Access underlying SeaDsa global analysis when SeaDsa backend is active.
  const seadsa::GlobalAnalysis *getSeaDsaGlobalAnalysis() const;
  seadsa::GlobalAnalysis *getSeaDsaGlobalAnalysis();
  /// Access underlying SparrowAA/Andersen result when SparrowAA backend is active.
  const AndersenAAResult *getAndersenAA() const;
  /// Access SeaDsa allocator wrapper info when SeaDsa backend is active.
  const seadsa::AllocWrapInfo *getSeaDsaAllocWrapInfo() const;
  /// Access SeaDsa complete call graph analysis when SeaDsa backend is active.
  seadsa::CompleteCallGraphAnalysis *getSeaDsaCompleteCallGraph() const;
  /// Access shared API/library specification manager (initialized lazily or
  /// during backend setup).
  const lotus::alias::AliasSpecManager *getSpecManager() const;
  const llvm::TargetLibraryInfoWrapperPass *getTargetLibraryInfo() const;

private:
  struct SeaDsaState;

  void initialize();
  static llvm::AliasResult querySeaDsaLocations(const SeaDsaState &state,
                                                const llvm::Module &module,
                                                const llvm::MemoryLocation &loc1,
                                                const llvm::MemoryLocation &loc2);
  llvm::AliasResult queryBackend(const llvm::Value *v1, const llvm::Value *v2);
  bool isValidPointerQuery(const llvm::Value *v1, const llvm::Value *v2) const;

  AAConfig _config;
  llvm::Module *_module;
  bool _initialized;

  std::unique_ptr<AndersenAAResult> _andersen_aa;
  std::unique_ptr<DyckAliasAnalysis> _dyck_aa;
  std::unique_ptr<UnderApprox::UnderApproxAA> _underapprox_aa;
  std::unique_ptr<llvm::CFLAndersAAResult> _cflanders_result;
  std::unique_ptr<llvm::CFLSteensAAResult> _cflsteens_result;
  std::unique_ptr<llvm::TargetLibraryInfoWrapperPass> _tli;
  std::unique_ptr<SeaDsaState> _seadsa_state;
  mutable std::unique_ptr<lotus::alias::AliasSpecManager> _spec_manager;
#if LOTUS_AA_WRAPPER_ENABLE_DDA
  std::unique_ptr<lotus::analysis::DemandDrivenAA> _dda_aa;
#endif
#if LOTUS_AA_WRAPPER_ENABLE_TPA
  std::unique_ptr<tpa::SemiSparsePointerAnalysis> _tpa_aa;
  std::unique_ptr<tpa::SemiSparseProgram> _tpa_program;
#endif
#if LOTUS_AA_WRAPPER_ENABLE_CCLYZER
  std::unique_ptr<lotus::cclyzer::CclyzerAA> _cclyzer_aa;
#endif

  llvm::AAResults *_llvm_aa;
};

class AliasAnalysisFactory {
public:
  static std::unique_ptr<AliasAnalysisWrapper> create(llvm::Module &M,
                                                      const AAConfig &config);
  static std::unique_ptr<AliasAnalysisWrapper> createAuto(llvm::Module &M);
  static std::string getTypeName(const AAConfig &config);

  // Convenience methods for common configurations
  static std::unique_ptr<AliasAnalysisWrapper>
  createSparrowAA(llvm::Module &M, unsigned kCFA = 0);
  static std::unique_ptr<AliasAnalysisWrapper> createAserPTA(llvm::Module &M,
                                                             unsigned kCFA = 0);
  static std::unique_ptr<AliasAnalysisWrapper> createTPA(llvm::Module &M,
                                                         unsigned kCFA = 0);
};

} // namespace lotus
