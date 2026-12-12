/*
 *
 * Author: rainoftime
 */
#include "Dataflow/WPDS/Backend/Model.h"
#include "Dataflow/WPDS/Backend/PreparedAnalysisImpl.h"
#include "Dataflow/WPDS/Backend/PreparedBackend.h"
#include "Dataflow/WPDS/InterProceduralDataFlow.h"
#include "Utils/LLVM/CallUtils.h"
#include "WPDS/CA.h"
#include "WPDS/SaturationProcess.h"
#ifdef WITNESS_TRACE
#include "WPDS/Witness.h"
#endif
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <sstream>
#include <unordered_map>

namespace wpds {

using namespace wpds;
using namespace llvm;

static bool isValueInInstructionScope(Value *v, const Function *f) {
  if (v == nullptr) {
    return false;
  }
  if (isa<GlobalValue>(v) || isa<Constant>(v)) {
    return true;
  }
  if (const auto *a = dyn_cast<Argument>(v)) {
    return a->getParent() == f;
  }
  if (const auto *i = dyn_cast<Instruction>(v)) {
    return i->getFunction() == f;
  }
  return true;
}

static void filterFactsToInstructionScope(Instruction *inst,
                                          std::set<Value *> &facts) {
  if (inst == nullptr) {
    facts.clear();
    return;
  }
  Function *f = inst->getFunction();
  if (f == nullptr) {
    return;
  }
  for (auto it = facts.begin(); it != facts.end();) {
    if (!isValueInInstructionScope(*it, f)) {
      it = facts.erase(it);
    } else {
      ++it;
    }
  }
}

static std::set<Value *> extractFilteredFacts(const DataFlowFacts &facts,
                                              const Function *f) {
  if (facts.isEmpty()) {
    return {};
  }
  const std::set<Value *> &raw = facts.getFacts();
  if (f == nullptr) {
    return raw;
  }
  bool allInScope = true;
  for (Value *v : raw) {
    if (!isValueInInstructionScope(v, f)) {
      allInScope = false;
      break;
    }
  }
  if (allInScope) {
    return raw;
  }
  std::set<Value *> filtered;
  for (Value *v : raw) {
    if (isValueInInstructionScope(v, f)) {
      filtered.insert(filtered.end(), v);
    }
  }
  return filtered;
}

static GenKillTransformer *materializeLegacyWeight(const GenKillValue &value) {
  return GenKillTransformer::makeGenKillTransformer(value);
}

namespace {

class EnginePreparedAnalysis final : public backend::PreparedAnalysisImpl {
public:
  EnginePreparedAnalysis(
      std::unique_ptr<backend::Model> model,
      std::unique_ptr<backend::PreparedBackend> selected,
      std::unique_ptr<backend::PreparedBackend> verification,
      std::vector<backend::StackSymbolId> roots,
      llvm::DenseMap<Instruction *, std::uint32_t> before,
      llvm::DenseMap<Instruction *, std::uint32_t> after,
      llvm::DenseMap<Instruction *, DataFlowFacts> localGen,
      llvm::DenseMap<Instruction *, DataFlowFacts> localKill,
      double loweringMilliseconds)
      : model(std::move(model)), selected(std::move(selected)),
        verification(std::move(verification)), roots(std::move(roots)),
        before(std::move(before)), after(std::move(after)),
        localGen(std::move(localGen)), localKill(std::move(localKill)),
        loweringMilliseconds(loweringMilliseconds) {
    sessionStatistics = this->selected->statistics();
    sessionStatistics.loweringMilliseconds = loweringMilliseconds;
  }

  std::unique_ptr<mono::DataFlowResult>
  solve(const std::set<Value *> &initialFacts) override {
    return solveImpl(initialFacts, WPDSObservationKind::ExactStack);
  }

  std::unique_ptr<mono::DataFlowResult>
  solveContextAggregated(const std::set<Value *> &initialFacts) override {
    return solveImpl(initialFacts, WPDSObservationKind::StackPrefix);
  }

  std::unique_ptr<mono::DataFlowResult>
  solveImpl(const std::set<Value *> &initialFacts,
            WPDSObservationKind observation) {
    error.clear();
    backend::Query query;
    query.operation = WPDSQueryKind::PostStar;
    query.observation = observation;
    query.initialState = 0;
    query.roots = roots;
    query.seed = GenKillValue::normalized(DataFlowFacts::EmptySet(),
                                          DataFlowFacts(initialFacts));

    backend::QueryResult result;
    if (!selected->solve(query, result, error)) {
      sessionStatistics = selected->statistics();
      sessionStatistics.loweringMilliseconds = loweringMilliseconds;
      return nullptr;
    }
    if (verification) {
      backend::QueryResult reference;
      std::string verificationError;
      if (!verification->solve(query, reference, verificationError)) {
        error = "legacy verification solve failed: " + verificationError;
        return nullptr;
      }
      for (backend::StackSymbolId symbol = 1;
           symbol < model->stackSymbolNames().size(); ++symbol) {
        const auto actual = result.observations.find(symbol);
        const auto expected = reference.observations.find(symbol);
        const bool actualReachable =
            actual != result.observations.end() && actual->second.reachable;
        const bool expectedReachable =
            expected != reference.observations.end() &&
            expected->second.reachable;
        const bool weightsMatch =
            !actualReachable ||
            (expectedReachable &&
             DataFlowFacts::Eq(
                 actual->second.summary.apply(DataFlowFacts::EmptySet()),
                 expected->second.summary.apply(DataFlowFacts::EmptySet())));
        if (actualReachable != expectedReachable || !weightsMatch) {
          std::ostringstream details;
          details << "WPDS backend verification mismatch at '"
                  << model->stackSymbolName(symbol) << "' for poststar: "
                  << "selected reachable=" << actualReachable;
          if (actualReachable) {
            details << " weight=";
            actual->second.summary.print(details);
          }
          details << ", legacy reachable=" << expectedReachable;
          if (expectedReachable) {
            details << " weight=";
            expected->second.summary.print(details);
          }
          error = details.str();
          return nullptr;
        }
      }
    }

    auto output = std::make_unique<mono::DataFlowResult>();
    std::vector<const backend::Observation *> obsBySymbol(
        model->stackSymbolNames().size(), nullptr);
    for (const auto &entry : result.observations) {
      if (entry.first < obsBySymbol.size()) {
        obsBySymbol[entry.first] = &entry.second;
      }
    }
    auto observationFor =
        [&](std::uint32_t symbol) -> const backend::Observation * {
      return symbol < obsBySymbol.size() ? obsBySymbol[symbol] : nullptr;
    };
    for (const auto &entry : after) {
      Instruction *instruction = entry.first;
      Function *fn = instruction->getFunction();
      const backend::Observation *out = observationFor(entry.second);
      if (out != nullptr && out->reachable) {
        DataFlowFacts outFacts = out->summary.apply(DataFlowFacts::EmptySet());
        if (!outFacts.isEmpty()) {
          std::set<Value *> filtered = extractFilteredFacts(outFacts, fn);
          if (!filtered.empty()) {
            output->OUT(instruction) = std::move(filtered);
          }
        }
      }

      auto beforeIt = before.find(instruction);
      if (beforeIt != before.end()) {
        const backend::Observation *in = observationFor(beforeIt->second);
        if (in != nullptr && in->reachable) {
          DataFlowFacts inFacts = in->summary.apply(DataFlowFacts::EmptySet());
          if (!inFacts.isEmpty()) {
            std::set<Value *> filtered = extractFilteredFacts(inFacts, fn);
            if (!filtered.empty()) {
              output->IN(instruction) = std::move(filtered);
            }
          }
        }
      }
      auto gen = localGen.find(instruction);
      if (gen != localGen.end()) {
        std::set<Value *> filtered = extractFilteredFacts(gen->second, fn);
        if (!filtered.empty()) {
          output->GEN(instruction) = std::move(filtered);
        }
      }
      auto kill = localKill.find(instruction);
      if (kill != localKill.end()) {
        std::set<Value *> filtered = extractFilteredFacts(kill->second, fn);
        if (!filtered.empty()) {
          output->KILL(instruction) = std::move(filtered);
        }
      }
    }
    sessionStatistics = selected->statistics();
    sessionStatistics.loweringMilliseconds = loweringMilliseconds;
    return output;
  }

  const WPDSBackendStatistics &statistics() const override {
    return sessionStatistics;
  }

  const std::string &lastError() const override { return error; }

private:
  std::unique_ptr<backend::Model> model;
  std::unique_ptr<backend::PreparedBackend> selected;
  std::unique_ptr<backend::PreparedBackend> verification;
  std::vector<backend::StackSymbolId> roots;
  llvm::DenseMap<Instruction *, std::uint32_t> before;
  llvm::DenseMap<Instruction *, std::uint32_t> after;
  llvm::DenseMap<Instruction *, DataFlowFacts> localGen;
  llvm::DenseMap<Instruction *, DataFlowFacts> localKill;
  double loweringMilliseconds = 0.0;
  WPDSBackendStatistics sessionStatistics;
  std::string error;
};

} // namespace

InterProceduralDataFlowEngine::InterProceduralDataFlowEngine()
    : controlState(str2key("q")) {}

InterProceduralDataFlowEngine::InterProceduralDataFlowEngine(
    WPDSBackendOptions options)
    : backendOptions(options), controlState(str2key("q")) {}

void InterProceduralDataFlowEngine::setBackendOptions(
    WPDSBackendOptions options) {
  backendOptions = options;
}

const WPDSBackendOptions &
InterProceduralDataFlowEngine::getBackendOptions() const {
  return backendOptions;
}

const WPDSBackendStatistics &
InterProceduralDataFlowEngine::getLastBackendStatistics() const {
  return lastBackendStatistics;
}

const std::string &InterProceduralDataFlowEngine::getLastError() const {
  return lastError;
}

void InterProceduralDataFlowEngine::setCalleeResolver(CalleeResolver resolver) {
  calleeResolver = std::move(resolver);
}

void InterProceduralDataFlowEngine::setExternalCallPolicy(
    ExternalCallPolicy policy) {
  externalCallPolicy = std::move(policy);
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runForwardAnalysis(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const std::set<Value *> &initialFacts) {
  return runAnalysis(m, createTransformer, initialFacts, true, {}, false);
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runBackwardAnalysis(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const std::set<Value *> &initialFacts) {
  return runAnalysis(m, createTransformer, initialFacts, false, {}, false);
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runForwardAnalysisWithAutomaton(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const AutomatonBuilder &buildInitialCA) {
  return runAnalysisWithAutomaton(m, createTransformer, buildInitialCA, true);
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runForwardAnalysisFromEntries(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const std::vector<Function *> &entryFunctions,
    const std::set<Value *> &initialFacts) {
  return runAnalysis(m, createTransformer, initialFacts, true, entryFunctions,
                     true);
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runBackwardAnalysisWithAutomaton(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const AutomatonBuilder &buildInitialCA) {
  return runAnalysisWithAutomaton(m, createTransformer, buildInitialCA, false);
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runBackwardAnalysisFromExits(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const std::vector<Function *> &exitFunctions,
    const std::set<Value *> &initialFacts) {
  return runAnalysis(m, createTransformer, initialFacts, false, exitFunctions,
                     true);
}

std::unique_ptr<PreparedAnalysis>
InterProceduralDataFlowEngine::prepareForwardAnalysis(
    Module &m, const std::function<GenKillTransformer *(Instruction *)>
                   &createTransformer) {
  using Clock = std::chrono::steady_clock;
  lastError.clear();
  if (!isWPDSBackendAvailable(backendOptions.backend)) {
    lastError = getWPDSBackendUnavailableReason(backendOptions.backend);
    return nullptr;
  }
  auto loweringStart = Clock::now();
  std::unique_ptr<backend::Model> model =
      buildModel(m, createTransformer, true);
  const double loweringMilliseconds =
      std::chrono::duration<double, std::milli>(Clock::now() - loweringStart)
          .count();

  std::vector<backend::StackSymbolId> roots;
  Function *mainFunction = m.getFunction("main");
  if (mainFunction != nullptr && !mainFunction->isDeclaration()) {
    roots.push_back(modelFunctionEntry.lookup(mainFunction));
  } else {
    for (const auto &entry : modelFunctionEntry) {
      roots.push_back(entry.second);
    }
  }
  std::unique_ptr<backend::PreparedBackend> selected = backend::prepareBackend(
      *model, backendOptions, WPDSQueryKind::PostStar, roots, lastError);
  if (!selected) {
    return nullptr;
  }
  std::unique_ptr<backend::PreparedBackend> verification;
  if (backendOptions.verifyAgainstLegacy &&
      backendOptions.backend != WPDSBackendKind::Legacy) {
    WPDSBackendOptions legacyOptions;
    verification = backend::prepareBackend(
        *model, legacyOptions, WPDSQueryKind::PostStar, roots, lastError);
    if (!verification) {
      return nullptr;
    }
  }

  auto implementation = std::make_unique<EnginePreparedAnalysis>(
      std::move(model), std::move(selected), std::move(verification), roots,
      modelInstBefore, modelInstAfter, localGenByInst, localKillByInst,
      loweringMilliseconds);
  return std::unique_ptr<PreparedAnalysis>(
      new PreparedAnalysis(std::move(implementation)));
}

std::unique_ptr<PreparedAnalysis>
InterProceduralDataFlowEngine::prepareBackwardAnalysis(
    Module &m, const std::function<GenKillTransformer *(Instruction *)>
                   &createTransformer) {
  using Clock = std::chrono::steady_clock;
  lastError.clear();
  if (!isWPDSBackendAvailable(backendOptions.backend)) {
    lastError = getWPDSBackendUnavailableReason(backendOptions.backend);
    return nullptr;
  }
  auto loweringStart = Clock::now();
  std::unique_ptr<backend::Model> model =
      buildModel(m, createTransformer, false);
  const double loweringMilliseconds =
      std::chrono::duration<double, std::milli>(Clock::now() - loweringStart)
          .count();

  std::vector<backend::StackSymbolId> roots;
  for (const auto &exit : modelFunctionExit) {
    roots.push_back(exit.second);
  }
  std::unique_ptr<backend::PreparedBackend> selected = backend::prepareBackend(
      *model, backendOptions, WPDSQueryKind::PostStar, roots, lastError);
  if (!selected) {
    return nullptr;
  }
  std::unique_ptr<backend::PreparedBackend> verification;
  if (backendOptions.verifyAgainstLegacy &&
      backendOptions.backend != WPDSBackendKind::Legacy) {
    WPDSBackendOptions legacyOptions;
    verification = backend::prepareBackend(
        *model, legacyOptions, WPDSQueryKind::PostStar, roots, lastError);
    if (!verification) {
      return nullptr;
    }
  }

  auto implementation = std::make_unique<EnginePreparedAnalysis>(
      std::move(model), std::move(selected), std::move(verification), roots,
      modelInstBefore, modelInstAfter, localGenByInst, localKillByInst,
      loweringMilliseconds);
  return std::unique_ptr<PreparedAnalysis>(
      new PreparedAnalysis(std::move(implementation)));
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runAnalysis(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const std::set<Value *> &initialFacts, bool isForward,
    const std::vector<Function *> &roots, bool explicitRoots) {
  using Clock = std::chrono::steady_clock;
  lastError.clear();
  lastResultCA.reset();
  lastAcceptState = std::nullopt;
  beforeSummaries.clear();
  afterSummaries.clear();

  if (!isWPDSBackendAvailable(backendOptions.backend)) {
    lastError = getWPDSBackendUnavailableReason(backendOptions.backend);
    currentResult.reset();
    return nullptr;
  }

  auto loweringStart = Clock::now();
  std::unique_ptr<backend::Model> model =
      buildModel(m, createTransformer, isForward);
  const double loweringMilliseconds =
      std::chrono::duration<double, std::milli>(Clock::now() - loweringStart)
          .count();

  backend::Query query;
  std::vector<backend::StackSymbolId> preprocessEntries;
  query.operation = WPDSQueryKind::PostStar;
  query.initialState = 0;
  query.seed = GenKillValue::normalized(DataFlowFacts::EmptySet(),
                                        DataFlowFacts(initialFacts));

  if (explicitRoots) {
    for (Function *function : roots) {
      if (function == nullptr) {
        continue;
      }
      auto &mapping = isForward ? modelFunctionEntry : modelFunctionExit;
      auto it = mapping.find(function);
      if (it == mapping.end()) {
        lastError = "WPDS query root is not a defined function in the model";
        currentResult.reset();
        return nullptr;
      }
      query.roots.push_back(it->second);
      preprocessEntries.push_back(it->second);
    }
  } else if (isForward) {
    Function *mainFunction = m.getFunction("main");
    if (mainFunction != nullptr && !mainFunction->isDeclaration()) {
      const auto mainEntry = modelFunctionEntry.lookup(mainFunction);
      query.roots.push_back(mainEntry);
      preprocessEntries.push_back(mainEntry);
    } else {
      for (const auto &entry : modelFunctionEntry) {
        query.roots.push_back(entry.second);
        preprocessEntries.push_back(entry.second);
      }
    }
  } else {
    for (const auto &exit : modelFunctionExit) {
      query.roots.push_back(exit.second);
      preprocessEntries.push_back(exit.second);
    }
  }

  std::unique_ptr<backend::PreparedBackend> prepared = backend::prepareBackend(
      *model, backendOptions, query.operation, preprocessEntries, lastError);
  if (!prepared) {
    currentResult.reset();
    return nullptr;
  }

  backend::QueryResult backendResult;
  if (!prepared->solve(query, backendResult, lastError)) {
    currentResult.reset();
    return nullptr;
  }

  if (backendOptions.verifyAgainstLegacy &&
      backendOptions.backend != WPDSBackendKind::Legacy) {
    WPDSBackendOptions legacyOptions;
    legacyOptions.backend = WPDSBackendKind::Legacy;
    std::string verificationError;
    std::unique_ptr<backend::PreparedBackend> reference =
        backend::prepareBackend(*model, legacyOptions, query.operation,
                                preprocessEntries, verificationError);
    backend::QueryResult referenceResult;
    if (!reference ||
        !reference->solve(query, referenceResult, verificationError)) {
      lastError = "legacy verification solve failed: " + verificationError;
      currentResult.reset();
      return nullptr;
    }
    for (backend::StackSymbolId symbol = 1;
         symbol < model->stackSymbolNames().size(); ++symbol) {
      const auto actual = backendResult.observations.find(symbol);
      const auto expected = referenceResult.observations.find(symbol);
      const bool actualReachable = actual != backendResult.observations.end() &&
                                   actual->second.reachable;
      const bool expectedReachable =
          expected != referenceResult.observations.end() &&
          expected->second.reachable;
      const bool weightsMatch =
          !actualReachable ||
          (expectedReachable &&
           DataFlowFacts::Eq(
               actual->second.summary.apply(DataFlowFacts::EmptySet()),
               expected->second.summary.apply(DataFlowFacts::EmptySet())));
      if (actualReachable != expectedReachable || !weightsMatch) {
        std::ostringstream details;
        details << "WPDS backend verification mismatch at '"
                << model->stackSymbolName(symbol) << "' for "
                << toString(query.operation)
                << ": selected reachable=" << actualReachable;
        if (actualReachable) {
          details << " weight=";
          actual->second.summary.print(details);
        }
        details << ", legacy reachable=" << expectedReachable;
        if (expectedReachable) {
          details << " weight=";
          expected->second.summary.print(details);
        }
        lastError = details.str();
        currentResult.reset();
        return nullptr;
      }
    }
  }

  currentResult = std::make_unique<mono::DataFlowResult>();
  extractModelResults(backendResult, currentResult);
  lastBackendStatistics = prepared->statistics();
  lastBackendStatistics.loweringMilliseconds = loweringMilliseconds;

  if (const auto *legacy = prepared->legacyResultAutomaton()) {
    lastResultCA = std::make_unique<CA<GenKillTransformer>>(*legacy);
    controlState = lastResultCA->initial_state();
    if (lastResultCA->final_states().size() == 1) {
      lastAcceptState = *lastResultCA->final_states().begin();
    }
    for (const auto &entry : modelInstTransfer) {
      instToKey[entry.first] = prepared->legacyKeyForSymbol(entry.second);
    }
    for (const auto &entry : modelInstBefore) {
      instPrevKey[entry.first] = prepared->legacyKeyForSymbol(entry.second);
    }
    for (const auto &entry : modelCallReturn) {
      callReturnToKey[entry.first] = prepared->legacyKeyForSymbol(entry.second);
    }
  }
  lastQuery = Query::poststar();
  return std::make_unique<mono::DataFlowResult>(*currentResult);
}

std::unique_ptr<mono::DataFlowResult>
InterProceduralDataFlowEngine::runAnalysisWithAutomaton(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    const AutomatonBuilder &buildInitialCA, bool isForward) {
  lastError.clear();
  if (backendOptions.backend != WPDSBackendKind::Legacy) {
    lastError = "caller-provided legacy configuration automata are supported "
                "only by the legacy WPDS backend";
    currentResult.reset();
    return nullptr;
  }

  // Model both directions as forward reachability over direction-specific
  // program graphs. This keeps interprocedural call/return wiring explicit.
  Semiring<GenKillTransformer> semiring(GenKillTransformer::one(), true);
  WPDS<GenKillTransformer> wpds(semiring, Query::poststar());

  // Build WPDS from LLVM module
  buildWPDS(m, wpds, createTransformer, isForward);

  // Build initial configuration automaton (in-place)
  CA<GenKillTransformer> resultCA(semiring);
  lastAcceptState = std::nullopt;
  buildInitialCA(resultCA);

  // Run saturation algorithm
  wpds::SaturationProcess<GenKillTransformer> satProcess(
      wpds, resultCA, semiring, Query::poststar());
  satProcess.poststar();

  // Extract results
  currentResult = std::make_unique<mono::DataFlowResult>();
  extractResults(m, resultCA, currentResult, isForward);

  // Cache for queries/witnesses
  lastResultCA = std::make_unique<CA<GenKillTransformer>>(resultCA);
  lastQuery = Query::poststar();

  return std::make_unique<mono::DataFlowResult>(*currentResult);
}

const std::set<Value *> &
InterProceduralDataFlowEngine::getInSet(Instruction *inst) const {
  if (!currentResult) {
    static std::set<Value *> emptySet;
    return emptySet;
  }
  return currentResult->IN(inst);
}

const std::set<Value *> &
InterProceduralDataFlowEngine::getOutSet(Instruction *inst) const {
  if (!currentResult) {
    static std::set<Value *> emptySet;
    return emptySet;
  }
  return currentResult->OUT(inst);
}

std::set<Value *> InterProceduralDataFlowEngine::queryFactsBeforeInstruction(
    Instruction *inst) const {
  if (currentResult) {
    return currentResult->IN(inst);
  }
  std::set<Value *> facts =
      queryFactsAtSymbol(getProgramPointKeyBeforeInstruction(inst));
  filterFactsToInstructionScope(inst, facts);
  return facts;
}

std::set<Value *> InterProceduralDataFlowEngine::queryFactsAfterInstruction(
    Instruction *inst) const {
  if (currentResult) {
    return currentResult->OUT(inst);
  }
  std::set<Value *> facts =
      queryFactsAtSymbol(getProgramPointKeyAfterInstruction(inst));
  filterFactsToInstructionScope(inst, facts);
  return facts;
}

::ref_ptr<GenKillTransformer>
InterProceduralDataFlowEngine::querySummaryBeforeInstruction(
    Instruction *inst) const {
  auto summary = beforeSummaries.find(inst);
  if (summary != beforeSummaries.end()) {
    return ::ref_ptr<GenKillTransformer>(
        materializeLegacyWeight(summary->second));
  }
  return querySummaryAtSymbol(getProgramPointKeyBeforeInstruction(inst));
}

::ref_ptr<GenKillTransformer>
InterProceduralDataFlowEngine::querySummaryAfterInstruction(
    Instruction *inst) const {
  auto summary = afterSummaries.find(inst);
  if (summary != afterSummaries.end()) {
    return ::ref_ptr<GenKillTransformer>(
        materializeLegacyWeight(summary->second));
  }
  return querySummaryAtSymbol(getProgramPointKeyAfterInstruction(inst));
}

wpds::wpds_key_t
InterProceduralDataFlowEngine::getProgramPointKeyBeforeInstruction(
    Instruction *inst) const {
  auto it = instPrevKey.find(inst);
  return it != instPrevKey.end() ? it->second : WPDS_EPSILON;
}

wpds::wpds_key_t
InterProceduralDataFlowEngine::getProgramPointKeyAfterInstruction(
    Instruction *inst) const {
  if (auto *callInst = dyn_cast_or_null<CallBase>(inst)) {
    auto retIt = callReturnToKey.find(callInst);
    if (retIt != callReturnToKey.end()) {
      return retIt->second;
    }
  }
  auto it = instToKey.find(inst);
  return it != instToKey.end() ? it->second : WPDS_EPSILON;
}

std::unique_ptr<backend::Model> InterProceduralDataFlowEngine::buildModel(
    Module &m,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    bool isForward) {
  using backend::ControlStateId;
  using backend::StackSymbolId;

  auto model = std::make_unique<backend::Model>();
  const ControlStateId control = model->addControlState("q");

  modelFunctionEntry.clear();
  modelFunctionExit.clear();
  modelInstAfter.clear();
  modelInstBefore.clear();
  modelInstTransfer.clear();
  modelBasicBlock.clear();
  modelCallReturn.clear();
  localGenByInst.clear();
  localKillByInst.clear();
  functionToKey.clear();
  functionExitToKey.clear();
  instToKey.clear();
  instPrevKey.clear();
  bbToKey.clear();
  callReturnToKey.clear();
  keyToInst.clear();

  std::size_t numDefinedFuncs = 0;
  std::size_t numBBs = 0;
  std::size_t numInsts = 0;
  std::size_t numCalls = 0;
  for (Function &function : m) {
    if (function.isDeclaration()) {
      continue;
    }
    ++numDefinedFuncs;
    for (BasicBlock &bb : function) {
      ++numBBs;
      for (Instruction &inst : bb) {
        ++numInsts;
        if (isa<CallBase>(&inst)) {
          ++numCalls;
        }
      }
    }
  }

  model->reserveSymbolsAndRules(
      numDefinedFuncs * 2 + numBBs + numInsts + numCalls * 2,
      numDefinedFuncs * 2 + numInsts + numCalls * 4 + numBBs * 2);
  modelFunctionEntry.reserve(numDefinedFuncs);
  modelFunctionExit.reserve(numDefinedFuncs);
  modelBasicBlock.reserve(numBBs);
  modelInstAfter.reserve(numInsts);
  modelInstBefore.reserve(numInsts);
  modelInstTransfer.reserve(numInsts);
  modelCallReturn.reserve(numCalls);

  llvm::DenseMap<Function *, std::string> functionTags;
  functionTags.reserve(numDefinedFuncs);
  llvm::DenseMap<Function *, llvm::SmallVector<Value *, 4>> calleeReturns;
  calleeReturns.reserve(numDefinedFuncs);

  std::size_t functionNumber = 0;
  std::string tagBuf;
  for (Function &function : m) {
    if (function.isDeclaration()) {
      continue;
    }
    llvm::StringRef name = function.getName();
    if (name.empty()) {
      name = "anonymous";
    }
    tagBuf.clear();
    tagBuf += 'f';
    tagBuf += std::to_string(functionNumber++);
    tagBuf += '_';
    tagBuf.append(name.data(), name.size());
    functionTags[&function] = tagBuf;

    StackSymbolId entry = model->addStackSymbol("entry_" + tagBuf);
    StackSymbolId exit = model->addStackSymbol("exit_" + tagBuf);
    modelFunctionEntry[&function] = entry;
    modelFunctionExit[&function] = exit;
    model->addProcedureEntry(entry);

    if (!function.getReturnType()->isVoidTy()) {
      auto &retVals = calleeReturns[&function];
      for (BasicBlock &block : function) {
        if (auto *ret = dyn_cast_or_null<ReturnInst>(block.getTerminator())) {
          if (Value *rv = ret->getReturnValue()) {
            retVals.push_back(rv);
          }
        }
      }
    }
  }

  std::string blockPrefix;
  for (Function &function : m) {
    if (function.isDeclaration()) {
      continue;
    }
    const std::string &funcTag = functionTags[&function];
    std::size_t blockNumber = 0;
    for (BasicBlock &block : function) {
      blockPrefix.clear();
      blockPrefix += funcTag;
      blockPrefix += "_bb";
      blockPrefix += std::to_string(blockNumber++);
      StackSymbolId blockSymbol = model->addStackSymbol(blockPrefix);
      modelBasicBlock[&block] = blockSymbol;
      StackSymbolId previous = blockSymbol;
      std::size_t instructionNumber = 0;
      for (Instruction &instruction : block) {
        tagBuf.clear();
        tagBuf += blockPrefix;
        tagBuf += "_i";
        tagBuf += std::to_string(instructionNumber++);
        StackSymbolId instructionSymbol = model->addStackSymbol(tagBuf);
        modelInstTransfer[&instruction] = instructionSymbol;
        modelInstAfter[&instruction] = instructionSymbol;
        modelInstBefore[&instruction] = previous;
        if (auto *call = dyn_cast<CallBase>(&instruction)) {
          tagBuf += "_return";
          StackSymbolId returnSymbol = model->addStackSymbol(tagBuf);
          modelCallReturn[call] = returnSymbol;
          modelInstAfter[&instruction] = returnSymbol;
          previous = returnSymbol;
        } else {
          previous = instructionSymbol;
        }
      }
    }
  }

  auto afterSymbol = [&](Instruction *instruction) -> StackSymbolId {
    auto it = modelInstAfter.find(instruction);
    return it == modelInstAfter.end() ? backend::Epsilon : it->second;
  };
  auto popBoundary = [&](StackSymbolId symbol, const std::string &origin) {
    model->addPopRule(control, symbol, control, GenKillValue::one(), origin);
  };
  const std::string fnEntryOrigin = "function entry";
  const std::string fnEntryRevOrigin = "function entry (reverse)";
  const std::string cfgEdgeOrigin = "CFG edge";
  const std::string cfgEdgeRevOrigin = "CFG edge (reverse)";
  const std::string fnRetOrigin = "function return";
  const std::string fnRetRevOrigin = "function return (reverse)";
  std::string originBuf;

  llvm::SmallVector<std::pair<Value *, Value *>, 8> forwardArgEdges;
  llvm::SmallVector<std::pair<Value *, Value *>, 8> reverseArgEdges;
  llvm::SmallVector<std::pair<Value *, Value *>, 8> forwardRetEdges;
  llvm::SmallVector<std::pair<Value *, Value *>, 8> reverseRetEdges;
  llvm::SmallVector<Function *, 4> resolvedCallees;

  for (Function &function : m) {
    if (function.isDeclaration()) {
      continue;
    }
    const StackSymbolId functionEntry = modelFunctionEntry.lookup(&function);
    const StackSymbolId functionExit = modelFunctionExit.lookup(&function);
    BasicBlock &entryBlock = function.getEntryBlock();
    const StackSymbolId entryBlockSymbol = modelBasicBlock.lookup(&entryBlock);

    if (isForward) {
      model->addReplaceRule(control, functionEntry, control, entryBlockSymbol,
                            GenKillValue::one(), fnEntryOrigin);
    } else {
      model->addReplaceRule(control, entryBlockSymbol, control, functionEntry,
                            GenKillValue::one(), fnEntryRevOrigin);
    }

    for (BasicBlock &block : function) {
      const StackSymbolId blockSymbol = modelBasicBlock.lookup(&block);
      if (!isForward && &block != &entryBlock) {
        for (BasicBlock *predecessor : predecessors(&block)) {
          if (predecessor == nullptr ||
              predecessor->getTerminator() == nullptr) {
            continue;
          }
          model->addReplaceRule(control, blockSymbol, control,
                                afterSymbol(predecessor->getTerminator()),
                                GenKillValue::one(), cfgEdgeRevOrigin);
        }
      }

      for (Instruction &instruction : block) {
        const StackSymbolId before = modelInstBefore.lookup(&instruction);
        const StackSymbolId transferAfter =
            modelInstTransfer.lookup(&instruction);

        ::ref_ptr<GenKillTransformer> transformer(
            createTransformer(&instruction));
        if (!transformer.get_ptr()) {
          transformer = GenKillTransformer::one();
        }
        if (!transformer->getGen().isEmpty()) {
          localGenByInst[&instruction] = transformer->getGen();
        }
        if (!transformer->getKill().isEmpty()) {
          localKillByInst[&instruction] = transformer->getKill();
        }
        const std::string &origin = model->stackSymbolName(transferAfter);

        if (isForward) {
          model->addReplaceRule(control, before, control, transferAfter,
                                transformer->getValue(), origin);
        } else {
          model->addReplaceRule(control, transferAfter, control, before,
                                transformer->getValue(), origin);
        }

        auto *call = dyn_cast<CallBase>(&instruction);
        if (call != nullptr) {
          const StackSymbolId after = modelCallReturn.lookup(call);
          resolvedCallees.clear();
          if (calleeResolver) {
            for (Function *c : calleeResolver(call)) {
              resolvedCallees.push_back(c);
            }
          } else if (auto *directCallee = dyn_cast<Function>(
                         call->getCalledOperand()
                             ->stripPointerCastsAndAliases())) {
            resolvedCallees.push_back(directCallee);
          }

          bool hasModeledCallee = false;
          bool hasUnmodeledCallee = resolvedCallees.empty();
          std::size_t calleeNumber = 0;

          for (Function *callee : resolvedCallees) {
            if (callee == nullptr || callee->isDeclaration()) {
              hasUnmodeledCallee = true;
              continue;
            }
            auto entryIt = modelFunctionEntry.find(callee);
            if (entryIt == modelFunctionEntry.end()) {
              hasUnmodeledCallee = true;
              continue;
            }
            const StackSymbolId calleeEntry = entryIt->second;
            const StackSymbolId calleeExit = modelFunctionExit.lookup(callee);
            hasModeledCallee = true;

            forwardArgEdges.clear();
            reverseArgEdges.clear();
            unsigned argumentIndex = 0;
            const unsigned numActuals = call->arg_size();
            for (Argument &formal : callee->args()) {
              if (argumentIndex >= numActuals) {
                break;
              }
              Value *actual = call->getArgOperand(argumentIndex);
              if (isForward) {
                forwardArgEdges.emplace_back(actual, &formal);
              } else {
                reverseArgEdges.emplace_back(&formal, actual);
              }
              ++argumentIndex;
            }

            forwardRetEdges.clear();
            reverseRetEdges.clear();
            if (!call->getType()->isVoidTy()) {
              auto retIt = calleeReturns.find(callee);
              if (retIt != calleeReturns.end()) {
                for (Value *returnValue : retIt->second) {
                  if (isForward) {
                    forwardRetEdges.emplace_back(returnValue, call);
                  } else {
                    reverseRetEdges.emplace_back(call, returnValue);
                  }
                }
              }
            }

            tagBuf.assign(model->stackSymbolName(after));
            tagBuf += "_callee";
            tagBuf += std::to_string(calleeNumber++);
            StackSymbolId pathContinuation = model->addStackSymbol(tagBuf);
            if (isForward) {
              originBuf.assign(origin);
              originBuf += " (call)";
              model->addPushRule(
                  control, transferAfter, control, calleeEntry,
                  pathContinuation,
                  GenKillValue::normalizedFlowEdges(
                      DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(),
                      forwardArgEdges.data(), forwardArgEdges.size()),
                  originBuf);
              originBuf.assign(origin);
              originBuf += " (callee return)";
              popBoundary(calleeExit, originBuf);
              originBuf.assign(origin);
              originBuf += " (return value)";
              model->addReplaceRule(
                  control, pathContinuation, control, after,
                  GenKillValue::normalizedFlowEdges(
                      DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(),
                      forwardRetEdges.data(), forwardRetEdges.size()),
                  originBuf);
            } else {
              originBuf.assign(origin);
              originBuf += " (reverse call)";
              model->addPushRule(
                  control, after, control, calleeExit, pathContinuation,
                  GenKillValue::normalizedFlowEdges(
                      DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(),
                      reverseRetEdges.data(), reverseRetEdges.size()),
                  originBuf);
              originBuf.assign(origin);
              originBuf += " (reverse callee return)";
              popBoundary(calleeEntry, originBuf);
              originBuf.assign(origin);
              originBuf += " (reverse arguments)";
              model->addReplaceRule(
                  control, pathContinuation, control, transferAfter,
                  GenKillValue::normalizedFlowEdges(
                      DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(),
                      reverseArgEdges.data(), reverseArgEdges.size()),
                  originBuf);
            }
          }

          if (hasUnmodeledCallee) {
            tagBuf.assign(model->stackSymbolName(after));
            tagBuf += "_unknown";
            StackSymbolId unknown = model->addStackSymbol(tagBuf);
            ::ref_ptr<GenKillTransformer> summary(
                buildUnknownCallSummary(call, m, isForward));
            if (isForward) {
              originBuf.assign(origin);
              originBuf += " (external)";
              model->addReplaceRule(control, transferAfter, control, unknown,
                                    summary->getValue(), originBuf);
              originBuf.assign(origin);
              originBuf += " (external return)";
              model->addReplaceRule(control, unknown, control, after,
                                    GenKillValue::one(), originBuf);
            } else {
              originBuf.assign(origin);
              originBuf += " (reverse external)";
              model->addReplaceRule(control, after, control, unknown,
                                    summary->getValue(), originBuf);
              originBuf.assign(origin);
              originBuf += " (reverse external return)";
              model->addReplaceRule(control, unknown, control, transferAfter,
                                    GenKillValue::one(), originBuf);
            }
          }

          if (isForward && (hasModeledCallee || hasUnmodeledCallee) &&
              instruction.isTerminator()) {
            originBuf.assign(origin);
            originBuf += " (invoke return site)";
            for (Instruction *returnSite :
                 lotus::llvm_utils::getNormalCallContinuations(call)) {
              if (returnSite != nullptr) {
                auto bbIt = modelBasicBlock.find(returnSite->getParent());
                if (bbIt != modelBasicBlock.end()) {
                  model->addReplaceRule(control, after, control, bbIt->second,
                                        GenKillValue::one(), originBuf);
                }
              }
            }
          }
          continue;
        }

        if (isa<ReturnInst>(&instruction)) {
          if (isForward) {
            model->addReplaceRule(control, transferAfter, control, functionExit,
                                  GenKillValue::one(), fnRetOrigin);
          } else {
            model->addReplaceRule(control, functionExit, control, transferAfter,
                                  GenKillValue::one(), fnRetRevOrigin);
          }
        }
      }

      if (isForward) {
        Instruction *terminator = block.getTerminator();
        if (terminator != nullptr && !isa<ReturnInst>(terminator) &&
            !isa<CallBase>(terminator)) {
          const StackSymbolId afterTerm = afterSymbol(terminator);
          for (BasicBlock *succ : llvm::successors(&block)) {
            if (succ != nullptr && !succ->empty()) {
              model->addReplaceRule(control, afterTerm, control,
                                    modelBasicBlock.lookup(succ),
                                    GenKillValue::one(), cfgEdgeOrigin);
            }
          }
        }
      }
    }
  }
  return model;
}

void InterProceduralDataFlowEngine::buildWPDS(
    Module &m, WPDS<GenKillTransformer> &legacyPds,
    const std::function<GenKillTransformer *(Instruction *)> &createTransformer,
    bool isForward) {
  static std::atomic<std::uint64_t> nextSession{0};
  const std::string prefix =
      "lotus_wpds_compat_" + std::to_string(++nextSession) + "_";
  std::unique_ptr<backend::Model> model =
      buildModel(m, createTransformer, isForward);

  std::vector<wpds_key_t> states;
  states.reserve(model->controlStateNames().size());
  for (const std::string &name : model->controlStateNames()) {
    states.push_back(new_str2key((prefix + "p_" + name).c_str()));
  }
  std::vector<wpds_key_t> symbols(model->stackSymbolNames().size(),
                                  WPDS_EPSILON);
  for (backend::StackSymbolId id = 1; id < model->stackSymbolNames().size();
       ++id) {
    symbols[id] =
        new_str2key((prefix + "g_" + model->stackSymbolName(id)).c_str());
  }

  controlState = states.front();
  functionToKey.clear();
  functionExitToKey.clear();
  instToKey.clear();
  instPrevKey.clear();
  bbToKey.clear();
  callReturnToKey.clear();
  keyToInst.clear();

  for (const auto &entry : modelFunctionEntry) {
    functionToKey[entry.first] = symbols[entry.second];
  }
  for (const auto &entry : modelFunctionExit) {
    functionExitToKey[entry.first] = symbols[entry.second];
  }
  for (const auto &entry : modelInstTransfer) {
    instToKey[entry.first] = symbols[entry.second];
    keyToInst[symbols[entry.second]] = entry.first;
  }
  for (const auto &entry : modelInstBefore) {
    instPrevKey[entry.first] = symbols[entry.second];
  }
  for (const auto &entry : modelBasicBlock) {
    bbToKey[entry.first] = symbols[entry.second];
  }
  for (const auto &entry : modelCallReturn) {
    callReturnToKey[entry.first] = symbols[entry.second];
  }

  for (const backend::Rule &rule : model->rules()) {
    GenKillTransformer *weight = materializeLegacyWeight(rule.weight);
    switch (rule.kind) {
    case backend::RuleKind::Pop:
      legacyPds.add_rule(states[rule.fromState], symbols[rule.fromStack],
                         states[rule.toState], weight);
      break;
    case backend::RuleKind::Replace:
      legacyPds.add_rule(states[rule.fromState], symbols[rule.fromStack],
                         states[rule.toState], symbols[rule.toStack1], weight);
      break;
    case backend::RuleKind::Push:
      legacyPds.add_rule(states[rule.fromState], symbols[rule.fromStack],
                         states[rule.toState], symbols[rule.toStack1],
                         symbols[rule.toStack2], weight);
      break;
    }
  }
}
void InterProceduralDataFlowEngine::buildInitialAutomaton(
    Module &m, CA<GenKillTransformer> &ca,
    const std::set<Value *> &initialFacts, bool isForward) {

  wpds_key_t acceptState = str2key("accept");
  lastAcceptState = acceptState;

  ca.add_initial_state(controlState);
  ca.add_final_state(acceptState);

  if (isForward) {
    // For forward analysis: start from main if present, otherwise seed all
    // entries.
    Function *mainFn = nullptr;
    for (auto &F : m) {
      if (F.isDeclaration())
        continue;
      if (F.getName() == "main") {
        mainFn = &F;
        break;
      }
    }
    GenKillTransformer *initTrans = GenKillTransformer::makeGenKillTransformer(
        DataFlowFacts::EmptySet(), DataFlowFacts(initialFacts));
    if (mainFn) {
      ca.add(controlState, functionToKey[mainFn], acceptState, initTrans);
    } else {
      for (auto &kv : functionToKey) {
        ca.add(controlState, kv.second, acceptState, initTrans);
      }
    }
  } else {
    // For backward analysis: start from all exit points
    for (auto &kv : functionExitToKey) {
      wpds_key_t exitKey = kv.second;

      GenKillTransformer *initTrans =
          GenKillTransformer::makeGenKillTransformer(
              DataFlowFacts::EmptySet(), DataFlowFacts(initialFacts));

      ca.add(controlState, exitKey, acceptState, initTrans);
    }
  }
}

void InterProceduralDataFlowEngine::buildSeedAutomatonForFunctions(
    CA<GenKillTransformer> &ca, const std::vector<Function *> &functions,
    const std::set<Value *> &initialFacts, bool useExitPoints) {
  wpds_key_t acceptState = str2key("accept");
  lastAcceptState = acceptState;

  ca.add_initial_state(controlState);
  ca.add_final_state(acceptState);

  GenKillTransformer *initTrans = GenKillTransformer::makeGenKillTransformer(
      DataFlowFacts::EmptySet(), DataFlowFacts(initialFacts));

  for (Function *function : functions) {
    if (function == nullptr) {
      continue;
    }
    auto &keyMap = useExitPoints ? functionExitToKey : functionToKey;
    auto it = keyMap.find(function);
    if (it == keyMap.end()) {
      continue;
    }
    ca.add(controlState, it->second, acceptState, initTrans);
  }
}

wpds_key_t InterProceduralDataFlowEngine::getKeyForFunction(Function *f) {
  auto it = functionToKey.find(f);
  if (it != functionToKey.end()) {
    return it->second;
  }
  return WPDS_EPSILON;
}

wpds_key_t
InterProceduralDataFlowEngine::getKeyForInstruction(Instruction *inst) {
  auto it = instToKey.find(inst);
  if (it != instToKey.end()) {
    return it->second;
  }
  return WPDS_EPSILON;
}

wpds_key_t InterProceduralDataFlowEngine::getKeyForBasicBlock(BasicBlock *bb) {
  auto it = bbToKey.find(bb);
  if (it != bbToKey.end()) {
    return it->second;
  }
  return WPDS_EPSILON;
}

wpds_key_t
InterProceduralDataFlowEngine::getKeyForCallSite(CallBase *callInst) {
  return getKeyForInstruction(callInst);
}

wpds_key_t
InterProceduralDataFlowEngine::getKeyForReturnSite(CallBase *callInst) {
  auto it = callReturnToKey.find(callInst);
  if (it != callReturnToKey.end()) {
    return it->second;
  }
  return WPDS_EPSILON;
}

void InterProceduralDataFlowEngine::extractResults(
    Module &m, CA<GenKillTransformer> &resultCA,
    std::unique_ptr<mono::DataFlowResult> &result, bool isForward) {
  (void)m;
  (void)isForward;

  wpds_key_t queryInit = resultCA.initial_state();
  if (queryInit == WPDS_EPSILON) {
    queryInit = controlState;
  }

  // Cache value-at-symbol queries to avoid repeated reglang_query work.
  struct KeyQueryResult {
    std::set<Value *> facts;
    std::optional<std::set<Value *>> gen;
    std::optional<std::set<Value *>> kill;
  };
  std::unordered_map<wpds_key_t, KeyQueryResult> cache;

  auto querySymbol = [&](wpds_key_t sym,
                         bool wantGenKill) -> const KeyQueryResult & {
    auto it = cache.find(sym);
    if (it != cache.end() && (!wantGenKill || (it->second.gen.has_value() &&
                                               it->second.kill.has_value()))) {
      return it->second;
    }

    // Query the regular language consisting of the single stack symbol `sym`.
    ::ref_ptr<GenKillTransformer> pathSummary(GenKillTransformer::zero());
    const auto &finals = resultCA.final_states();
    auto tpair = resultCA.match(queryInit, sym);
    for (auto tIt = tpair.first; tIt != tpair.second; ++tIt) {
      const auto &trans = *tIt;
      if (finals.find(trans->to_state()) != finals.end()) {
        pathSummary = ::ref_ptr<GenKillTransformer>(
            pathSummary->combine(trans->semiring_element().get_ptr()));
      }
    }
    KeyQueryResult res;
    // Treat zero (no path / empty intersection) explicitly so we don't rely on
    // zero()->apply semantics.
    if (pathSummary.get_ptr() &&
        !pathSummary->equal(GenKillTransformer::zero())) {
      DataFlowFacts outFacts = pathSummary->apply(DataFlowFacts::EmptySet());
      res.facts = outFacts.getFacts();
      if (wantGenKill) {
        res.gen = pathSummary->getGen().getFacts();
        res.kill = pathSummary->getKill().getFacts();
      }
    }

    if (it == cache.end()) {
      cache.emplace(sym, std::move(res));
      return cache.find(sym)->second;
    }
    it->second = std::move(res);
    return it->second;
  };

  // Compute IN/OUT directly from the saturated automaton.
  for (auto &kv : instToKey) {
    Instruction *inst = kv.first;
    Function *fn = inst->getFunction();
    wpds_key_t afterKey = getProgramPointKeyAfterInstruction(inst);

    // OUT at instruction = value at the "after-inst" program-point symbol.
    const auto &outRes = querySymbol(afterKey, /*wantGenKill=*/true);
    if (!outRes.facts.empty()) {
      result->OUT(inst) = outRes.facts;
      filterFactsToInstructionScope(inst, result->OUT(inst));
    }

    // IN at instruction = value at the program-point symbol that precedes the
    // instruction.
    auto pkIt = instPrevKey.find(inst);
    if (pkIt != instPrevKey.end()) {
      const auto &inRes = querySymbol(pkIt->second, /*wantGenKill=*/false);
      if (!inRes.facts.empty()) {
        result->IN(inst) = inRes.facts;
        filterFactsToInstructionScope(inst, result->IN(inst));
      }
    }

    auto genIt = localGenByInst.find(inst);
    if (genIt != localGenByInst.end()) {
      std::set<Value *> filtered = extractFilteredFacts(genIt->second, fn);
      if (!filtered.empty()) {
        result->GEN(inst) = std::move(filtered);
      }
    }
    auto killIt = localKillByInst.find(inst);
    if (killIt != localKillByInst.end()) {
      std::set<Value *> filtered = extractFilteredFacts(killIt->second, fn);
      if (!filtered.empty()) {
        result->KILL(inst) = std::move(filtered);
      }
    }
  }
}

void InterProceduralDataFlowEngine::extractModelResults(
    const backend::QueryResult &backendResult,
    std::unique_ptr<mono::DataFlowResult> &result) {
  std::size_t maxSym = 0;
  for (const auto &entry : backendResult.observations) {
    if (entry.first > maxSym) {
      maxSym = entry.first;
    }
  }
  std::vector<const backend::Observation *> obsBySymbol(maxSym + 1, nullptr);
  for (const auto &entry : backendResult.observations) {
    obsBySymbol[entry.first] = &entry.second;
  }
  auto observation = [&](std::uint32_t symbol) -> const backend::Observation * {
    return symbol < obsBySymbol.size() ? obsBySymbol[symbol] : nullptr;
  };

  for (const auto &entry : modelInstAfter) {
    Instruction *instruction = entry.first;
    Function *fn = instruction->getFunction();
    const backend::Observation *after = observation(entry.second);
    if (after != nullptr && after->reachable) {
      afterSummaries[instruction] = after->summary;
      DataFlowFacts outFacts = after->summary.apply(DataFlowFacts::EmptySet());
      if (!outFacts.isEmpty()) {
        std::set<Value *> filtered = extractFilteredFacts(outFacts, fn);
        if (!filtered.empty()) {
          result->OUT(instruction) = std::move(filtered);
        }
      }
    }

    auto beforeSymbol = modelInstBefore.find(instruction);
    if (beforeSymbol != modelInstBefore.end()) {
      const backend::Observation *before = observation(beforeSymbol->second);
      if (before != nullptr && before->reachable) {
        beforeSummaries[instruction] = before->summary;
        DataFlowFacts inFacts =
            before->summary.apply(DataFlowFacts::EmptySet());
        if (!inFacts.isEmpty()) {
          std::set<Value *> filtered = extractFilteredFacts(inFacts, fn);
          if (!filtered.empty()) {
            result->IN(instruction) = std::move(filtered);
          }
        }
      }
    }

    auto gen = localGenByInst.find(instruction);
    if (gen != localGenByInst.end()) {
      std::set<Value *> filtered = extractFilteredFacts(gen->second, fn);
      if (!filtered.empty()) {
        result->GEN(instruction) = std::move(filtered);
      }
    }
    auto kill = localKillByInst.find(instruction);
    if (kill != localKillByInst.end()) {
      std::set<Value *> filtered = extractFilteredFacts(kill->second, fn);
      if (!filtered.empty()) {
        result->KILL(instruction) = std::move(filtered);
      }
    }
  }
}

const wpds::CA<GenKillTransformer> *
InterProceduralDataFlowEngine::getLastResultAutomaton() const {
  return lastResultCA.get();
}

::ref_ptr<GenKillTransformer>
InterProceduralDataFlowEngine::querySummaryAtSymbol(
    wpds::wpds_key_t symbol) const {
  if (!lastResultCA || symbol == WPDS_EPSILON) {
    return ::ref_ptr<GenKillTransformer>(GenKillTransformer::zero());
  }

  wpds_key_t queryInit = lastResultCA->initial_state();
  if (queryInit == WPDS_EPSILON) {
    queryInit = controlState;
  }

  ::ref_ptr<GenKillTransformer> summary(GenKillTransformer::zero());
  const auto &finals = lastResultCA->final_states();
  auto tpair = lastResultCA->match(queryInit, symbol);
  for (auto tIt = tpair.first; tIt != tpair.second; ++tIt) {
    const auto &trans = *tIt;
    if (finals.find(trans->to_state()) != finals.end()) {
      summary = ::ref_ptr<GenKillTransformer>(
          summary->combine(trans->semiring_element().get_ptr()));
    }
  }
  return summary;
}

std::set<Value *> InterProceduralDataFlowEngine::queryFactsAtSymbol(
    wpds::wpds_key_t symbol) const {
  auto summary = querySummaryAtSymbol(symbol);
  if (!summary.get_ptr() || summary->equal(GenKillTransformer::zero())) {
    return {};
  }
  DataFlowFacts facts = summary->apply(DataFlowFacts::EmptySet());
  return facts.getFacts();
}

::ref_ptr<GenKillTransformer>
InterProceduralDataFlowEngine::queryRegularLanguage(
    const wpds::CA<GenKillTransformer> &lang) const {
  if (!lastResultCA) {
    return ::ref_ptr<GenKillTransformer>(GenKillTransformer::zero());
  }
  return lastResultCA->reglang_query(lang);
}

GenKillTransformer *InterProceduralDataFlowEngine::buildUnknownCallSummary(
    CallBase *callInst, Module &m, bool isForward) const {
  if (callInst == nullptr) {
    return GenKillTransformer::one();
  }

  std::vector<Value *> pointerObjects =
      MemoryObjectFact::pointerArgumentObjects(callInst);
  std::vector<GlobalValue *> globals = MemoryObjectFact::trackedGlobals(m);

  if (externalCallPolicy.buildSummary) {
    if (GenKillTransformer *custom = externalCallPolicy.buildSummary(
            callInst, pointerObjects, globals)) {
      return custom;
    }
  }

  DataFlowFacts killFacts = DataFlowFacts::EmptySet();
  std::set<Value *> genSet;
  std::map<Value *, DataFlowFacts> flow;
  if (!externalCallPolicy.preserveIdentity) {
    for (Value *object : pointerObjects) {
      MemoryObjectFact::addRepresentativeFact(killFacts, object);
    }
    for (GlobalValue *global : globals) {
      MemoryObjectFact::addRepresentativeFact(killFacts, global);
    }
  }

  if (!callInst->getType()->isVoidTy()) {
    const bool mayFlowFromPointers =
        externalCallPolicy.flowPointerArgumentsToReturn &&
        !pointerObjects.empty();
    const bool mayFlowFromGlobals =
        externalCallPolicy.flowGlobalsToReturn && !globals.empty();
    const bool mayGenerateReturn = mayFlowFromPointers || mayFlowFromGlobals;

    if (isForward) {
      if (mayFlowFromPointers && externalCallPolicy.preserveIdentity) {
        for (Value *object : pointerObjects) {
          MemoryObjectFact::addFlow(flow, object, callInst);
        }
      }
      if (mayFlowFromGlobals && externalCallPolicy.preserveIdentity) {
        for (GlobalValue *global : globals) {
          MemoryObjectFact::addFlow(flow, global, callInst);
        }
      }
      if (!externalCallPolicy.preserveIdentity && mayGenerateReturn) {
        genSet.insert(callInst);
      }
    } else {
      if (mayFlowFromPointers) {
        for (Value *object : pointerObjects) {
          MemoryObjectFact::addFlow(flow, callInst, object);
        }
      }
      if (mayFlowFromGlobals) {
        for (GlobalValue *global : globals) {
          MemoryObjectFact::addFlow(flow, callInst, global);
        }
      }
    }
  }

  return GenKillTransformer::makeGenKillTransformer(
      killFacts, DataFlowFacts(genSet), flow);
}

#ifdef WITNESS_TRACE
std::string InterProceduralDataFlowEngine::getWitnessDagDotForTransition(
    wpds::wpds_key_t from, wpds::wpds_key_t stack, wpds::wpds_key_t to) const {
  if (!lastResultCA) {
    return "";
  }
  wpds::CA<GenKillTransformer>::catrans_t trans;
  if (!lastResultCA->find(from, stack, to, trans) || !trans.get_ptr()) {
    return "";
  }
  auto wit = trans->witness();
  if (!wit.get_ptr()) {
    return "";
  }

  using witness_path_t =
      wpds::ref_ptr<wpds::CAPathOfWitness<GenKillTransformer>>;
  witness_path_t path(
      new wpds::CAPathOfWitness<GenKillTransformer>(wit, witness_path_t(0)));
  auto dag =
      wpds::DAGWitnessForPath<GenKillTransformer>::createFromCAPathOfWitness(
          path, lastQuery);
  std::ostringstream oss;
  dag->print(oss);
  return oss.str();
}

std::string InterProceduralDataFlowEngine::getWitnessDagDotForInstruction(
    Instruction *inst) const {
  if (!lastAcceptState.has_value()) {
    return "";
  }
  auto it = instToKey.find(inst);
  if (it == instToKey.end()) {
    return "";
  }
  return getWitnessDagDotForTransition(controlState, it->second,
                                       *lastAcceptState);
}
#endif

} // namespace wpds
