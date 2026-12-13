#include "Concurrency/ValueFlow/FSMPTA.h"

namespace lotus::analysis {

FSMPTA::FSMPTA(const SVFG &threadAwareGraph)
    : FSMPTA(threadAwareGraph, Config{}) {}

FSMPTA::FSMPTA(const SVFG &threadAwareGraph, Config config)
    : solver_(threadAwareGraph, [&]() {
        lotus::alias::FlowSensitivePTA::Config solverConfig;
        solverConfig.setBackend = config.setBackend;
        solverConfig.scope = config.scope;
        solverConfig.connectIndirectCall = std::move(config.connectIndirectCall);
        solverConfig.threadAware = true;
        return solverConfig;
      }()) {}

} // namespace lotus::analysis
