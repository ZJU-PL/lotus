#pragma once

#include "Dataflow/Mono/Support/Result.h"
#include "Dataflow/WPDS/Backend.h"
#include "Dataflow/WPDS/Core/GenKillTransformer.h"
#include "Dataflow/WPDS/Core/MemoryObjectFact.h"
#include "Dataflow/WPDS/PreparedAnalysis.h"
#include "llvm/ADT/DenseMap.h"
#include "WPDS/CA.h"
#include "WPDS/WPDS.h"
#include "WPDS/KeySource.h"
#include "WPDS/Keys.h"
#include "WPDS/RefPtr.h"
#include "WPDS/Semiring.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace wpds {

namespace backend {
class Model;
struct QueryResult;
} // namespace backend

/**
 * Engine for interprocedural dataflow analysis via weighted PDS (WPDS).
 *
 * Encodes a program's supergraph as a WPDS (Section 4 of the paper), runs
 * backward or forward saturation (GPR / Algorithm 1), and extracts concrete
 * IN/OUT fact sets per instruction for may analyses. The regular-language
 * query interface is an expert API over the saturated configuration automaton.
 *
 * @see Reps, Schwoon, Jha: "Weighted Pushdown Systems and their Application
 *      to Interprocedural Dataflow Analysis"
 */
class InterProceduralDataFlowEngine {
public:
  using AutomatonBuilder = std::function<void(wpds::CA<GenKillTransformer> &)>;
  using CalleeResolver = std::function<std::vector<Function *>(CallBase *)>;

  struct ExternalCallPolicy {
    bool preserveIdentity = true;
    bool flowPointerArgumentsToReturn = true;
    bool flowGlobalsToReturn = false;
    std::function<GenKillTransformer *(CallBase *, const std::vector<Value *> &,
                                       const std::vector<GlobalValue *> &)>
        buildSummary;
  };

  InterProceduralDataFlowEngine();
  explicit InterProceduralDataFlowEngine(WPDSBackendOptions options);
  ~InterProceduralDataFlowEngine() = default;

  void setBackendOptions(WPDSBackendOptions options);
  const WPDSBackendOptions &getBackendOptions() const;
  const WPDSBackendStatistics &getLastBackendStatistics() const;
  const std::string &getLastError() const;

  void setCalleeResolver(CalleeResolver resolver);
  void setExternalCallPolicy(ExternalCallPolicy policy);

  // Main method to run forward inter-procedural dataflow analysis
  std::unique_ptr<mono::DataFlowResult>
  runForwardAnalysis(Module &m,
                     const std::function<GenKillTransformer *(Instruction *)>
                         &createTransformer,
                     const std::set<Value *> &initialFacts = {});

  // Run forward analysis with a caller-provided initial configuration automaton
  std::unique_ptr<mono::DataFlowResult> runForwardAnalysisWithAutomaton(
      Module &m,
      const std::function<GenKillTransformer *(Instruction *)>
          &createTransformer,
      const AutomatonBuilder &buildInitialCA);

  std::unique_ptr<mono::DataFlowResult> runForwardAnalysisFromEntries(
      Module &m,
      const std::function<GenKillTransformer *(Instruction *)>
          &createTransformer,
      const std::vector<Function *> &entryFunctions,
      const std::set<Value *> &initialFacts = {});

  // Main method to run backward inter-procedural dataflow analysis
  std::unique_ptr<mono::DataFlowResult>
  runBackwardAnalysis(Module &m,
                      const std::function<GenKillTransformer *(Instruction *)>
                          &createTransformer,
                      const std::set<Value *> &initialFacts = {});

  // Run backward analysis with a caller-provided initial configuration
  // automaton
  std::unique_ptr<mono::DataFlowResult> runBackwardAnalysisWithAutomaton(
      Module &m,
      const std::function<GenKillTransformer *(Instruction *)>
          &createTransformer,
      const AutomatonBuilder &buildInitialCA);

  std::unique_ptr<mono::DataFlowResult> runBackwardAnalysisFromExits(
      Module &m,
      const std::function<GenKillTransformer *(Instruction *)>
          &createTransformer,
      const std::vector<Function *> &exitFunctions,
      const std::set<Value *> &initialFacts = {});

  std::unique_ptr<PreparedAnalysis> prepareForwardAnalysis(
      Module &m, const std::function<GenKillTransformer *(Instruction *)>
                     &createTransformer);
  std::unique_ptr<PreparedAnalysis> prepareBackwardAnalysis(
      Module &m, const std::function<GenKillTransformer *(Instruction *)>
                     &createTransformer);

  // Helper methods to query results
  const std::set<Value *> &getInSet(Instruction *inst) const;
  const std::set<Value *> &getOutSet(Instruction *inst) const;
  std::set<Value *> queryFactsBeforeInstruction(Instruction *inst) const;
  std::set<Value *> queryFactsAfterInstruction(Instruction *inst) const;
  ::ref_ptr<GenKillTransformer>
  querySummaryBeforeInstruction(Instruction *inst) const;
  ::ref_ptr<GenKillTransformer>
  querySummaryAfterInstruction(Instruction *inst) const;
  wpds::wpds_key_t getProgramPointKeyBeforeInstruction(Instruction *inst) const;
  wpds::wpds_key_t getProgramPointKeyAfterInstruction(Instruction *inst) const;

  // Access the last saturated configuration automaton (if any)
  const wpds::CA<GenKillTransformer> *getLastResultAutomaton() const;

  // Query a regular language of stack configurations against the last automaton
  ::ref_ptr<GenKillTransformer>
  queryRegularLanguage(const wpds::CA<GenKillTransformer> &lang) const;

#ifdef WITNESS_TRACE
  // Return a DOT graph for the witness DAG of a specific transition
  std::string getWitnessDagDotForTransition(wpds::wpds_key_t from,
                                            wpds::wpds_key_t stack,
                                            wpds::wpds_key_t to) const;

  // Convenience: return DOT graph for the witness DAG of an instruction query
  // in the default automaton (controlState -> instKey -> accept)
  std::string getWitnessDagDotForInstruction(Instruction *inst) const;
#endif

private:
  std::unique_ptr<mono::DataFlowResult>
  runAnalysis(Module &m,
              const std::function<GenKillTransformer *(Instruction *)>
                  &createTransformer,
              const std::set<Value *> &initialFacts, bool isForward,
              const std::vector<Function *> &roots, bool explicitRoots);

  std::unique_ptr<mono::DataFlowResult> runAnalysisWithAutomaton(
      Module &m,
      const std::function<GenKillTransformer *(Instruction *)>
          &createTransformer,
      const AutomatonBuilder &buildInitialCA, bool isForward);

  std::unique_ptr<backend::Model>
  buildModel(Module &m,
             const std::function<GenKillTransformer *(Instruction *)>
                 &createTransformer,
             bool isForward);

  // Convert LLVM Module directly to the legacy WPDS for the compatible
  // caller-supplied automaton API.
  void buildWPDS(Module &m, wpds::WPDS<GenKillTransformer> &wpds,
                 const std::function<GenKillTransformer *(Instruction *)>
                     &createTransformer,
                 bool isForward);

  // Create a configuration automaton for the initial states
  void buildInitialAutomaton(Module &m, wpds::CA<GenKillTransformer> &ca,
                             const std::set<Value *> &initialFacts,
                             bool isForward);
  void buildSeedAutomatonForFunctions(wpds::CA<GenKillTransformer> &ca,
                                      const std::vector<Function *> &functions,
                                      const std::set<Value *> &initialFacts,
                                      bool useExitPoints);
  ::ref_ptr<GenKillTransformer>
  querySummaryAtSymbol(wpds::wpds_key_t symbol) const;
  std::set<Value *> queryFactsAtSymbol(wpds::wpds_key_t symbol) const;
  GenKillTransformer *buildUnknownCallSummary(CallBase *callInst, Module &m,
                                              bool isForward) const;

  // Map program elements to WPDS keys. These return the exact keys used in the
  // engine's internal WPDS encoding when such keys exist.
  wpds::wpds_key_t getKeyForFunction(Function *f);
  wpds::wpds_key_t getKeyForInstruction(Instruction *inst);
  wpds::wpds_key_t getKeyForBasicBlock(BasicBlock *bb);
  wpds::wpds_key_t getKeyForCallSite(CallBase *callInst);
  wpds::wpds_key_t getKeyForReturnSite(CallBase *callInst);

  // Extract dataflow results from the resulting automaton
  void extractResults(Module &m, wpds::CA<GenKillTransformer> &resultCA,
                      std::unique_ptr<mono::DataFlowResult> &result,
                      bool isForward);
  void extractModelResults(const backend::QueryResult &backendResult,
                           std::unique_ptr<mono::DataFlowResult> &result);

  // Map program elements to WPDS keys and vice versa
  llvm::DenseMap<Function *, wpds::wpds_key_t> functionToKey;
  llvm::DenseMap<Function *, wpds::wpds_key_t> functionExitToKey;
  llvm::DenseMap<Instruction *, wpds::wpds_key_t> instToKey;
  llvm::DenseMap<Instruction *, wpds::wpds_key_t> instPrevKey;
  llvm::DenseMap<BasicBlock *, wpds::wpds_key_t> bbToKey;
  llvm::DenseMap<CallBase *, wpds::wpds_key_t> callReturnToKey;
  std::unordered_map<wpds::wpds_key_t, Instruction *> keyToInst;
  llvm::DenseMap<Instruction *, DataFlowFacts> localGenByInst;
  llvm::DenseMap<Instruction *, DataFlowFacts> localKillByInst;

  llvm::DenseMap<Function *, std::uint32_t> modelFunctionEntry;
  llvm::DenseMap<Function *, std::uint32_t> modelFunctionExit;
  llvm::DenseMap<Instruction *, std::uint32_t> modelInstAfter;
  llvm::DenseMap<Instruction *, std::uint32_t> modelInstBefore;
  llvm::DenseMap<Instruction *, std::uint32_t> modelInstTransfer;
  llvm::DenseMap<BasicBlock *, std::uint32_t> modelBasicBlock;
  llvm::DenseMap<CallBase *, std::uint32_t> modelCallReturn;
  llvm::DenseMap<Instruction *, GenKillValue> beforeSummaries;
  llvm::DenseMap<Instruction *, GenKillValue> afterSummaries;

  // Maintain the dataflow result for the most recent analysis
  std::unique_ptr<mono::DataFlowResult> currentResult;
  std::unique_ptr<wpds::CA<GenKillTransformer>> lastResultCA;
  Query lastQuery = Query::user();
  std::optional<wpds::wpds_key_t> lastAcceptState;
  CalleeResolver calleeResolver;
  ExternalCallPolicy externalCallPolicy;
  WPDSBackendOptions backendOptions;
  WPDSBackendStatistics lastBackendStatistics;
  std::string lastError;

  // Single WPDS control state shared by rules and the initial automaton
  wpds::wpds_key_t controlState;
};

} // namespace wpds

