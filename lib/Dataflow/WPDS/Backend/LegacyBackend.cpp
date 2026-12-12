#include "Dataflow/WPDS/Backend/PreparedBackend.h"
#include "Dataflow/WPDS/Core/GenKillTransformer.h"
#include "WPDS/CA.h"
#include "WPDS/KeySource.h"
#include "WPDS/SaturationProcess.h"
#include "WPDS/WPDS.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace wpds::backend {
namespace {

using Clock = std::chrono::steady_clock;

double milliseconds(Clock::time_point begin, Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - begin).count();
}

GenKillTransformer *legacyWeight(const GenKillValue &value) {
  return GenKillTransformer::makeGenKillTransformer(value);
}

class LegacyPreparedBackend final : public PreparedBackend {
public:
  LegacyPreparedBackend(const Model &model, WPDSQueryKind queryKind)
      : queryKind(queryKind), semiring(GenKillTransformer::one(), true),
        pds(semiring, queryKind == WPDSQueryKind::PostStar
                          ? ::wpds::Query::poststar()
                          : ::wpds::Query::prestar()) {
    auto start = Clock::now();
    static std::atomic<std::uint64_t> nextSession{0};
    const std::string prefix =
        "lotus_wpds_" + std::to_string(++nextSession) + "_";

    std::string keyBuf;
    controlKeys.reserve(model.controlStateNames().size());
    for (const std::string &name : model.controlStateNames()) {
      keyBuf = prefix;
      keyBuf += "p_";
      keyBuf += name;
      controlKeys.push_back(new_str2key(keyBuf.c_str()));
    }
    stackKeys.resize(model.stackSymbolNames().size(), WPDS_EPSILON);
    keyToSymbol.reserve(model.stackSymbolNames().size());
    for (StackSymbolId id = 1; id < model.stackSymbolNames().size(); ++id) {
      keyBuf = prefix;
      keyBuf += "g_";
      keyBuf += model.stackSymbolName(id);
      const wpds_key_t key = new_str2key(keyBuf.c_str());
      stackKeys[id] = key;
      keyToSymbol.emplace(key, id);
    }

    for (const Rule &rule : model.rules()) {
      GenKillTransformer *weight = legacyWeight(rule.weight);
      switch (rule.kind) {
      case RuleKind::Pop:
        pds.add_rule(controlKeys[rule.fromState], stackKeys[rule.fromStack],
                     controlKeys[rule.toState], weight);
        ++stats.popRuleCount;
        break;
      case RuleKind::Replace:
        pds.add_rule(controlKeys[rule.fromState], stackKeys[rule.fromStack],
                     controlKeys[rule.toState], stackKeys[rule.toStack1],
                     weight);
        ++stats.replaceRuleCount;
        break;
      case RuleKind::Push:
        pds.add_rule(controlKeys[rule.fromState], stackKeys[rule.fromStack],
                     controlKeys[rule.toState], stackKeys[rule.toStack1],
                     stackKeys[rule.toStack2], weight);
        ++stats.pushRuleCount;
        break;
      }
    }

    stats.selectedBackend = WPDSBackendKind::Legacy;
    stats.effectiveBackend = WPDSBackendKind::Legacy;
    stats.query = queryKind;
    stats.controlStateCount = model.controlStateNames().size();
    stats.stackSymbolCount = model.stackSymbolNames().size() - 1;
    stats.preparationCount = 1;
    stats.preparationMilliseconds = milliseconds(start, Clock::now());
  }

  bool solve(const Query &query, QueryResult &result,
             std::string &error) override {
    if (query.operation != queryKind) {
      error = "prepared WPDS session query direction mismatch";
      return false;
    }
    if (query.initialState >= controlKeys.size()) {
      error = "WPDS query refers to an unknown control state";
      return false;
    }
    if (query.roots.empty()) {
      error = "WPDS query must contain at least one root symbol";
      return false;
    }
    for (StackSymbolId root : query.roots) {
      if (root == Epsilon || root >= stackKeys.size()) {
        error = "WPDS query refers to an unknown or epsilon root symbol";
        return false;
      }
    }

    auto solveStart = Clock::now();
    CA<GenKillTransformer> input(semiring);
    const wpds_key_t initial = controlKeys[query.initialState];
    const wpds_key_t accept = new_str2key(
        ("lotus_wpds_accept_" + std::to_string(++querySerial)).c_str());
    input.add_initial_state(initial);
    input.add_final_state(accept);
    for (StackSymbolId root : query.roots) {
      input.add(initial, stackKeys[root], accept, legacyWeight(query.seed));
    }

    lastResult = std::make_unique<CA<GenKillTransformer>>(input);
    SaturationProcess<GenKillTransformer> saturation(
        pds, *lastResult, semiring,
        queryKind == WPDSQueryKind::PostStar ? ::wpds::Query::poststar()
                                             : ::wpds::Query::prestar());
    if (queryKind == WPDSQueryKind::PostStar) {
      saturation.poststar();
    } else {
      saturation.prestar();
    }
    stats.solvingMilliseconds += milliseconds(solveStart, Clock::now());

    auto decodeStart = Clock::now();
    result.observations.clear();
    std::vector<::ref_ptr<GenKillTransformer>> obsWeights(stackKeys.size());
    const wpds_key_t queryInitial = lastResult->initial_state();
    const auto &finalSet = lastResult->final_states();

    if (queryInitial != WPDS_EPSILON && !finalSet.empty()) {
      if (query.observation == WPDSObservationKind::ExactStack) {
        auto tpair = lastResult->match(queryInitial);
        for (auto it = tpair.first; it != tpair.second; ++it) {
          const auto &trans = *it;
          if (finalSet.find(trans->to_state()) == finalSet.end()) {
            continue;
          }
          auto symIt = keyToSymbol.find(trans->stack());
          if (symIt == keyToSymbol.end()) {
            continue;
          }
          const StackSymbolId id = symIt->second;
          GenKillTransformer *w = trans->semiring_element().get_ptr();
          if (!obsWeights[id].get_ptr()) {
            obsWeights[id] = trans->semiring_element();
          } else {
            obsWeights[id] =
                ::ref_ptr<GenKillTransformer>(obsWeights[id]->combine(w));
          }
        }
      } else {
        struct RawEdge {
          std::uint32_t from;
          std::uint32_t to;
          GenKillTransformer *weight;
        };
        struct InitEdge {
          StackSymbolId symId;
          std::uint32_t to;
          GenKillTransformer *weight;
        };
        struct InEdge {
          std::uint32_t from;
          GenKillTransformer *weight;
        };

        struct Collector final
            : public ::wpds::util::TransActionFunctor<GenKillTransformer> {
          const std::unordered_map<wpds_key_t, StackSymbolId> &keyToSymbol;
          wpds_key_t queryInitial;
          std::unordered_map<wpds_key_t, std::uint32_t> stateIds;
          std::vector<std::uint32_t> inDegrees;
          std::vector<std::uint8_t> isInitTarget;
          std::vector<RawEdge> rawEdges;
          std::vector<InitEdge> initEdges;

          Collector(
              const std::unordered_map<wpds_key_t, StackSymbolId> &keyToSymbol,
              wpds_key_t queryInitial)
              : keyToSymbol(keyToSymbol), queryInitial(queryInitial) {}

          std::uint32_t getOrCreateState(wpds_key_t key) {
            auto it = stateIds.find(key);
            if (it != stateIds.end()) {
              return it->second;
            }
            const std::uint32_t id = static_cast<std::uint32_t>(inDegrees.size());
            stateIds.emplace(key, id);
            inDegrees.push_back(0);
            isInitTarget.push_back(0);
            return id;
          }

          void operator()(const catrans_t &t) override {
            auto symIt = keyToSymbol.find(t->stack());
            if (symIt == keyToSymbol.end()) {
              return;
            }
            const std::uint32_t fromId = getOrCreateState(t->from_state());
            const std::uint32_t toId = getOrCreateState(t->to_state());
            GenKillTransformer *w = t->semiring_element().get_ptr();
            rawEdges.push_back(RawEdge{fromId, toId, w});
            ++inDegrees[toId];
            if (t->from_state() == queryInitial) {
              initEdges.push_back(InitEdge{symIt->second, toId, w});
              isInitTarget[toId] = 1;
            }
          }
        };

        Collector collector(keyToSymbol, queryInitial);
        collector.stateIds.reserve(lastResult->states().size() + 4);
        collector.inDegrees.reserve(lastResult->states().size() + 4);
        collector.isInitTarget.reserve(lastResult->states().size() + 4);
        lastResult->for_each(collector);
        for (wpds_key_t fKey : finalSet) {
          collector.getOrCreateState(fKey);
        }

        const std::uint32_t numStates =
            static_cast<std::uint32_t>(collector.inDegrees.size());
        std::vector<std::uint32_t> inOffsets(numStates + 1, 0);
        for (std::uint32_t s = 0; s < numStates; ++s) {
          inOffsets[s + 1] = inOffsets[s] + collector.inDegrees[s];
        }
        std::vector<InEdge> inEdges(inOffsets.back());
        std::vector<std::uint32_t> writeCursor = inOffsets;
        for (const RawEdge &e : collector.rawEdges) {
          inEdges[writeCursor[e.to]++] = InEdge{e.from, e.weight};
        }

        std::vector<::ref_ptr<GenKillTransformer>> stateWeights(numStates);
        std::vector<std::uint8_t> inQueue(numStates, 0);
        std::vector<std::uint32_t> queue;
        queue.reserve(numStates);
        for (wpds_key_t fKey : finalSet) {
          const std::uint32_t fId = collector.stateIds.at(fKey);
          stateWeights[fId] = GenKillTransformer::one();
          if (!inQueue[fId]) {
            inQueue[fId] = 1;
            queue.push_back(fId);
          }
        }

        std::size_t head = 0;
        while (head < queue.size()) {
          const std::uint32_t qPrime = queue[head++];
          inQueue[qPrime] = 0;
          GenKillTransformer *qPrimeW = stateWeights[qPrime].get_ptr();
          for (std::uint32_t eIdx = inOffsets[qPrime];
               eIdx < inOffsets[qPrime + 1]; ++eIdx) {
            const InEdge &edge = inEdges[eIdx];
            if (!collector.isInitTarget[edge.from] &&
                inOffsets[edge.from] == inOffsets[edge.from + 1]) {
              continue;
            }
            ::ref_ptr<GenKillTransformer> extended(
                (queryKind == WPDSQueryKind::PostStar)
                    ? qPrimeW->extend(edge.weight)
                    : edge.weight->extend(qPrimeW));
            if (extended->equal(GenKillTransformer::zero())) {
              continue;
            }
            GenKillTransformer *oldW = stateWeights[edge.from].get_ptr();
            if (oldW == nullptr) {
              stateWeights[edge.from] = std::move(extended);
              if (!inQueue[edge.from]) {
                inQueue[edge.from] = 1;
                queue.push_back(edge.from);
              }
            } else {
              ::ref_ptr<GenKillTransformer> combined(
                  oldW->combine(extended.get_ptr()));
              if (!combined->equal(oldW)) {
                stateWeights[edge.from] = std::move(combined);
                if (!inQueue[edge.from]) {
                  inQueue[edge.from] = 1;
                  queue.push_back(edge.from);
                }
              }
            }
          }
        }

        for (const InitEdge &e : collector.initEdges) {
          GenKillTransformer *suffixW = stateWeights[e.to].get_ptr();
          if (suffixW == nullptr ||
              suffixW->equal(GenKillTransformer::zero())) {
            continue;
          }
          ::ref_ptr<GenKillTransformer> path(
              (queryKind == WPDSQueryKind::PostStar)
                  ? suffixW->extend(e.weight)
                  : e.weight->extend(suffixW));
          if (path->equal(GenKillTransformer::zero())) {
            continue;
          }
          if (!obsWeights[e.symId].get_ptr()) {
            obsWeights[e.symId] = std::move(path);
          } else {
            obsWeights[e.symId] = ::ref_ptr<GenKillTransformer>(
                obsWeights[e.symId]->combine(path.get_ptr()));
          }
        }
      }
    }

    for (StackSymbolId id = 1; id < stackKeys.size(); ++id) {
      Observation observation;
      GenKillTransformer *summary = obsWeights[id].get_ptr();
      if (summary != nullptr && !summary->equal(GenKillTransformer::zero())) {
        observation.reachable = true;
        observation.summary = summary->getValue();
      }
      result.observations.emplace_hint(result.observations.end(), id,
                                       std::move(observation));
    }
    stats.decodingMilliseconds += milliseconds(decodeStart, Clock::now());
    ++stats.queryCount;
    return true;
  }

  const WPDSBackendStatistics &statistics() const override { return stats; }

  const CA<GenKillTransformer> *legacyResultAutomaton() const override {
    return lastResult.get();
  }

  unsigned long legacyKeyForSymbol(StackSymbolId id) const override {
    return id < stackKeys.size() ? stackKeys[id] : WPDS_EPSILON;
  }

private:
  WPDSQueryKind queryKind;
  Semiring<GenKillTransformer> semiring;
  WPDS<GenKillTransformer> pds;
  std::vector<wpds_key_t> controlKeys;
  std::vector<wpds_key_t> stackKeys;
  std::unordered_map<wpds_key_t, StackSymbolId> keyToSymbol;
  std::unique_ptr<CA<GenKillTransformer>> lastResult;
  WPDSBackendStatistics stats;
  std::uint64_t querySerial = 0;
};

} // namespace

std::unique_ptr<PreparedBackend> prepareLegacyBackend(const Model &model,
                                                      WPDSQueryKind queryKind) {
  return std::make_unique<LegacyPreparedBackend>(model, queryKind);
}

} // namespace wpds::backend
