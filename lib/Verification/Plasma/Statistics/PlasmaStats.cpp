//===-- Verification/Plasma/Statistics/PlasmaStats.cpp
//-------------------------===//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Statistics/PlasmaStats.h"

#include <cstddef>
#include <sstream>
#include <stdexcept>
#include <string>

namespace lotus {
namespace plasma {

std::size_t PlasmaStats::KeyHash::operator()(Key k) const {
  return static_cast<std::size_t>(k);
}

namespace {

const char *keyToString(PlasmaStats::Key k) {
  switch (k) {
#define PLASMA_KEY(x)                                                            \
  case PlasmaStats::Key::x:                                                      \
    return #x;
    PLASMA_KEY(OVERALL_TIME)
    PLASMA_KEY(ICFG_INTERPRETER_ENTERED_PROCEDURES)
    PLASMA_KEY(DAG_INTERPRETER_EARLY_EXIT_QUERIES_NONTRIVIAL)
    PLASMA_KEY(DAG_INTERPRETER_EARLY_EXITS)
    PLASMA_KEY(TOOLS_POST_APPLICATIONS)
    PLASMA_KEY(TOOLS_POST_TIME)
    PLASMA_KEY(TOOLS_POST_CALL_APPLICATIONS)
    PLASMA_KEY(TOOLS_POST_CALL_TIME)
    PLASMA_KEY(TOOLS_POST_RETURN_APPLICATIONS)
    PLASMA_KEY(TOOLS_POST_RETURN_TIME)
    PLASMA_KEY(TOOLS_QUANTIFIERELIM_APPLICATIONS)
    PLASMA_KEY(TOOLS_QUANTIFIERELIM_TIME)
    PLASMA_KEY(TOOLS_QUANTIFIERELIM_MAX_TIME)
    PLASMA_KEY(FLUID_QUERY_TIME)
    PLASMA_KEY(FLUID_QUERIES)
    PLASMA_KEY(FLUID_YES_ANSWERS)
    PLASMA_KEY(DOMAIN_JOIN_APPLICATIONS)
    PLASMA_KEY(DOMAIN_JOIN_TIME)
    PLASMA_KEY(DOMAIN_ALPHA_APPLICATIONS)
    PLASMA_KEY(DOMAIN_ALPHA_TIME)
    PLASMA_KEY(DOMAIN_WIDEN_APPLICATIONS)
    PLASMA_KEY(DOMAIN_WIDEN_TIME)
    PLASMA_KEY(DOMAIN_ISSUBSETEQ_APPLICATIONS)
    PLASMA_KEY(DOMAIN_ISSUBSETEQ_TIME)
    PLASMA_KEY(DOMAIN_ISBOTTOM_APPLICATIONS)
    PLASMA_KEY(DOMAIN_ISBOTTOM_TIME)
    PLASMA_KEY(LOOP_SUMMARIZER_APPLICATIONS)
    PLASMA_KEY(LOOP_SUMMARIZER_CACHE_MISSES)
    PLASMA_KEY(LOOP_SUMMARIZER_OVERALL_TIME)
    PLASMA_KEY(LOOP_SUMMARIZER_NEW_COMPUTATION_TIME)
    PLASMA_KEY(LOOP_SUMMARIZER_FIXPOINT_ITERATIONS)
    PLASMA_KEY(CALL_SUMMARIZER_APPLICATIONS)
    PLASMA_KEY(CALL_SUMMARIZER_CACHE_MISSES)
    PLASMA_KEY(CALL_SUMMARIZER_OVERALL_TIME)
    PLASMA_KEY(CALL_SUMMARIZER_NEW_COMPUTATION_TIME)
    PLASMA_KEY(PROCEDURE_GRAPH_BUILDER_TIME)
    PLASMA_KEY(PATH_EXPR_TIME)
    PLASMA_KEY(REGEX_TO_DAG_TIME)
    PLASMA_KEY(DAG_COMPRESSION_TIME)
    PLASMA_KEY(DAG_COMPRESSION_PROCESSED_NODES)
    PLASMA_KEY(DAG_COMPRESSION_RETAINED_NODES)
    PLASMA_KEY(FLUID_ABSTRACTIONS_APPLIED)
    PLASMA_KEY(LOOP_WIDENING_TOP_FALLBACKS)
    PLASMA_KEY(CALL_DEPTH_TRUNCATIONS)
    PLASMA_KEY(CALL_CACHE_TRUNCATIONS)
    PLASMA_KEY(RECURSION_FIXPOINT_TOP_FALLBACKS)
#undef PLASMA_KEY
  }
  return "";
}

PlasmaStats::Key stringToKey(const std::string &s) {
#define PLASMA_KEY(x)                                                            \
  if (s == #x)                                                                 \
    return PlasmaStats::Key::x;
  PLASMA_KEY(OVERALL_TIME)
  PLASMA_KEY(ICFG_INTERPRETER_ENTERED_PROCEDURES)
  PLASMA_KEY(DAG_INTERPRETER_EARLY_EXIT_QUERIES_NONTRIVIAL)
  PLASMA_KEY(DAG_INTERPRETER_EARLY_EXITS)
  PLASMA_KEY(TOOLS_POST_APPLICATIONS)
  PLASMA_KEY(TOOLS_POST_TIME)
  PLASMA_KEY(TOOLS_POST_CALL_APPLICATIONS)
  PLASMA_KEY(TOOLS_POST_CALL_TIME)
  PLASMA_KEY(TOOLS_POST_RETURN_APPLICATIONS)
  PLASMA_KEY(TOOLS_POST_RETURN_TIME)
  PLASMA_KEY(TOOLS_QUANTIFIERELIM_APPLICATIONS)
  PLASMA_KEY(TOOLS_QUANTIFIERELIM_TIME)
  PLASMA_KEY(TOOLS_QUANTIFIERELIM_MAX_TIME)
  PLASMA_KEY(FLUID_QUERY_TIME)
  PLASMA_KEY(FLUID_QUERIES)
  PLASMA_KEY(FLUID_YES_ANSWERS)
  PLASMA_KEY(DOMAIN_JOIN_APPLICATIONS)
  PLASMA_KEY(DOMAIN_JOIN_TIME)
  PLASMA_KEY(DOMAIN_ALPHA_APPLICATIONS)
  PLASMA_KEY(DOMAIN_ALPHA_TIME)
  PLASMA_KEY(DOMAIN_WIDEN_APPLICATIONS)
  PLASMA_KEY(DOMAIN_WIDEN_TIME)
  PLASMA_KEY(DOMAIN_ISSUBSETEQ_APPLICATIONS)
  PLASMA_KEY(DOMAIN_ISSUBSETEQ_TIME)
  PLASMA_KEY(DOMAIN_ISBOTTOM_APPLICATIONS)
  PLASMA_KEY(DOMAIN_ISBOTTOM_TIME)
  PLASMA_KEY(LOOP_SUMMARIZER_APPLICATIONS)
  PLASMA_KEY(LOOP_SUMMARIZER_CACHE_MISSES)
  PLASMA_KEY(LOOP_SUMMARIZER_OVERALL_TIME)
  PLASMA_KEY(LOOP_SUMMARIZER_NEW_COMPUTATION_TIME)
  PLASMA_KEY(LOOP_SUMMARIZER_FIXPOINT_ITERATIONS)
  PLASMA_KEY(CALL_SUMMARIZER_APPLICATIONS)
  PLASMA_KEY(CALL_SUMMARIZER_CACHE_MISSES)
  PLASMA_KEY(CALL_SUMMARIZER_OVERALL_TIME)
  PLASMA_KEY(CALL_SUMMARIZER_NEW_COMPUTATION_TIME)
  PLASMA_KEY(PROCEDURE_GRAPH_BUILDER_TIME)
  PLASMA_KEY(PATH_EXPR_TIME)
  PLASMA_KEY(REGEX_TO_DAG_TIME)
  PLASMA_KEY(DAG_COMPRESSION_TIME)
  PLASMA_KEY(DAG_COMPRESSION_PROCESSED_NODES)
  PLASMA_KEY(DAG_COMPRESSION_RETAINED_NODES)
  PLASMA_KEY(FLUID_ABSTRACTIONS_APPLIED)
  PLASMA_KEY(LOOP_WIDENING_TOP_FALLBACKS)
  PLASMA_KEY(CALL_DEPTH_TRUNCATIONS)
  PLASMA_KEY(CALL_CACHE_TRUNCATIONS)
  PLASMA_KEY(RECURSION_FIXPOINT_TOP_FALLBACKS)
#undef PLASMA_KEY
  throw std::invalid_argument("Unknown PlasmaStats key: " + s);
}

} // namespace

bool PlasmaStats::keyIsStopwatch(Key k) {
  switch (k) {
  case Key::OVERALL_TIME:
  case Key::TOOLS_POST_TIME:
  case Key::TOOLS_POST_CALL_TIME:
  case Key::TOOLS_POST_RETURN_TIME:
  case Key::TOOLS_QUANTIFIERELIM_TIME:
  case Key::TOOLS_QUANTIFIERELIM_MAX_TIME:
  case Key::FLUID_QUERY_TIME:
  case Key::DOMAIN_JOIN_TIME:
  case Key::DOMAIN_ALPHA_TIME:
  case Key::DOMAIN_WIDEN_TIME:
  case Key::DOMAIN_ISSUBSETEQ_TIME:
  case Key::DOMAIN_ISBOTTOM_TIME:
  case Key::LOOP_SUMMARIZER_OVERALL_TIME:
  case Key::LOOP_SUMMARIZER_NEW_COMPUTATION_TIME:
  case Key::CALL_SUMMARIZER_OVERALL_TIME:
  case Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME:
  case Key::PROCEDURE_GRAPH_BUILDER_TIME:
  case Key::PATH_EXPR_TIME:
  case Key::REGEX_TO_DAG_TIME:
  case Key::DAG_COMPRESSION_TIME:
    return true;
  default:
    return false;
  }
}

std::uint64_t PlasmaStats::getValue(const std::string &keyName) const {
  return getValue(stringToKey(keyName));
}

std::uint64_t PlasmaStats::getValue(Key k) const {
  if (keyIsStopwatch(k)) {
    if (k == Key::TOOLS_QUANTIFIERELIM_MAX_TIME)
      return static_cast<std::uint64_t>(maxDuration(k).count());
    return static_cast<std::uint64_t>(duration(k).count());
  }
  return counter(k);
}

std::vector<std::string> PlasmaStats::getKeys() const {
  std::vector<std::string> out;
  for (int i = 0; i < static_cast<int>(Key::RECURSION_FIXPOINT_TOP_FALLBACKS) + 1;
       ++i) {
    Key k = static_cast<Key>(i);
    const char *n = keyToString(k);
    if (n && *n)
      out.push_back(n);
  }
  return out;
}

std::vector<std::string> PlasmaStats::getStopwatches() const {
  std::vector<std::string> out;
  for (int i = 0; i < static_cast<int>(Key::RECURSION_FIXPOINT_TOP_FALLBACKS) + 1;
       ++i) {
    Key k = static_cast<Key>(i);
    if (keyIsStopwatch(k)) {
      const char *n = keyToString(k);
      if (n && *n)
        out.push_back(n);
    }
  }
  return out;
}

void PlasmaStats::increment(Key k, std::uint64_t by) { counters_[k] += by; }

void PlasmaStats::add(Key k, std::uint64_t summand) { counters_[k] += summand; }

void PlasmaStats::start(Key k) {
  const int level = ++stopwatchNesting_[k];
  if (level == 1) {
    starts_[k] = Clock::now();
  }
}

void PlasmaStats::stop(Key k) {
  auto it = stopwatchNesting_.find(k);
  if (it == stopwatchNesting_.end() || it->second < 1) {
    return;
  }
  const int level = --it->second;
  if (level == 0) {
    auto startIt = starts_.find(k);
    if (startIt != starts_.end()) {
      durations_[k] += std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now() - startIt->second);
    }
  }
}

void PlasmaStats::startMax(Key k) {
  const int level = ++stopwatchNesting_[k];
  if (level == 1) {
    maxStarts_[k] = Clock::now();
  }
}

void PlasmaStats::stopMax(Key k) {
  auto it = stopwatchNesting_.find(k);
  if (it == stopwatchNesting_.end() || it->second < 1) {
    return;
  }
  const int level = --it->second;
  if (level == 0) {
    auto startIt = maxStarts_.find(k);
    if (startIt != maxStarts_.end()) {
      auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now() - startIt->second);
      durations_[k] += elapsed;
      auto &maxVal = maxDurations_[k];
      if (elapsed > maxVal) {
        maxVal = elapsed;
      }
    }
  }
}

std::uint64_t PlasmaStats::counter(Key k) const {
  auto it = counters_.find(k);
  return it == counters_.end() ? 0 : it->second;
}

std::chrono::nanoseconds PlasmaStats::duration(Key k) const {
  auto it = durations_.find(k);
  return it == durations_.end() ? std::chrono::nanoseconds(0) : it->second;
}

std::chrono::nanoseconds PlasmaStats::maxDuration(Key k) const {
  auto it = maxDurations_.find(k);
  return it == maxDurations_.end() ? std::chrono::nanoseconds(0) : it->second;
}

} // namespace plasma
} // namespace lotus
