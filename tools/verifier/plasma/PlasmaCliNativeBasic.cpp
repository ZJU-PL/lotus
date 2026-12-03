// PlasmaCliNativeBasic.cpp - Basic native domain runners for lotus-verify-plasma.

#include "PlasmaCliNativeRunner.h"

#include "Verification/Plasma/Domain/Core/ReachabilityDomain.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"

namespace lotus {
namespace plasma {

namespace {

void reportEqState(const std::string &label, const EqDomain &dom,
                   const EqState &state, bool reachabilityOnly) {
  if (reachabilityOnly) {
    llvm::outs() << label
                 << (dom.isBottom(state) ? " is not reachable\n"
                                         : " is reachable\n");
  } else if (dom.isBottom(state)) {
    llvm::outs() << label << ": unreachable (bottom)\n";
  } else {
    llvm::outs() << label << ": state (eq domain)\n"
                 << "  tracked values: " << state.keys().size();
    if (!state.memory().empty())
      llvm::outs() << ", memory regions: " << state.memory().size();
    llvm::outs() << "\n";
  }
}

void reportExplicitState(const std::string &label,
                         const ExplicitValueDomain &dom,
                         const ExplicitValueState &state,
                         bool reachabilityOnly) {
  if (reachabilityOnly) {
    llvm::outs() << label
                 << (dom.isBottom(state) ? " is not reachable\n"
                                         : " is reachable\n");
  } else if (dom.isBottom(state)) {
    llvm::outs() << label << ": unreachable (bottom)\n";
  } else {
    llvm::outs() << label << ": state (explicit value domain)\n"
                 << "  constants: " << state.map_.size();
    if (!state.memory_.empty())
      llvm::outs() << ", memory regions: " << state.memory_.size();
    llvm::outs() << "\n";
  }
}

} // namespace

bool runPlasmaCliBasicDomains(const PlasmaCliNativeContext &ctx) {
  const bool isPureReachability =
      ctx.reachabilityOnly && ctx.domSpec == "Reachability";
  if (isPureReachability) {
    if (ctx.interprocedural && ctx.errorLocations) {
      ReachabilityDomain<Transition> dom;
      runInterproceduralErrorLocations<ReachabilityDomain<Transition>, bool>(
          ctx.module, ctx.entryFuncs, ctx.errorLois, dom, true, "reachability",
          true, ctx.plasmaOpts,
          [](const std::string &lbl, const bool &r) {
            llvm::outs() << lbl
                         << (r ? " is reachable\n" : " is not reachable\n");
          },
          ctx.oracle);
    } else if (ctx.interprocedural) {
      ReachabilityDomain<Transition> dom;
      bool reachable =
          ctx.targetBlock
              ? isReachableInterprocedural(ctx.module, ctx.entryFuncs,
                                           ctx.targetFunc, *ctx.targetBlock,
                                           ctx.plasmaOpts)
              : analyzeInterproceduralToReturn<bool>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc, true, dom,
                    ctx.plasmaOpts);
      llvm::outs() << ctx.label
                   << (reachable ? " is reachable\n" : " is not reachable\n");
    } else {
      bool reachable = false;
      if (ctx.targetBlock) {
        reachable = isReachable(ctx.targetFunc, *ctx.targetBlock, ctx.plasmaOpts);
      } else {
        ReachabilityDomain<Transition> dom;
        reachable =
            analyzeToReturnGeneric(ctx.targetFunc, true, dom, ctx.plasmaOpts);
      }
      llvm::outs() << ctx.label
                   << (reachable ? " is reachable\n" : " is not reachable\n");
    }
    return true;
  }

  if (ctx.domSpec.empty() || ctx.domSpec.equals_insensitive("Interval") ||
      ctx.domSpec.equals_insensitive("both")) {
    IntervalDomain dom(nullptr, ctx.aa, ctx.oracle);
    if (ctx.interprocedural && ctx.errorLocations) {
      runInterproceduralErrorLocations<IntervalDomain, IntervalState>(
          ctx.module, ctx.entryFuncs, ctx.errorLois, dom, IntervalState(false),
          "interval", ctx.reachabilityOnly, ctx.plasmaOpts,
          [&](const std::string &lbl, const IntervalState &st) {
            reportNative(lbl, dom.isBottom(st), st, "interval",
                         ctx.reachabilityOnly);
          },
          ctx.oracle);
    } else if (ctx.interprocedural) {
      IntervalState state =
          ctx.targetBlock
              ? analyzeInterproceduralTo<IntervalState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc,
                    *ctx.targetBlock, IntervalState(false), dom, ctx.plasmaOpts)
              : analyzeInterproceduralToReturn<IntervalState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc,
                    IntervalState(false), dom, ctx.plasmaOpts);
      reportNative(ctx.label, dom.isBottom(state), state, "interval",
                   ctx.reachabilityOnly);
    } else {
      IntervalState state =
          ctx.targetBlock
              ? analyzeToWithIntervalDomain(ctx.targetFunc, *ctx.targetBlock,
                                            IntervalState(false), ctx.plasmaOpts)
              : analyzeToReturnWithIntervalDomain(
                    ctx.targetFunc, IntervalState(false), ctx.plasmaOpts);
      reportNative(ctx.label, dom.isBottom(state), state, "interval",
                   ctx.reachabilityOnly);
    }
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Wrapped") ||
      ctx.domSpec.equals_insensitive("WrappedInterval")) {
    WrappedIntervalDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(
        ctx, dom, WrappedIntervalState(false), "wrapped interval",
        [&](const std::string &lbl, const WrappedIntervalState &st) {
          reportNative(lbl, dom.isBottom(st), st, "wrapped",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("SplitWrapped") ||
      ctx.domSpec.equals_insensitive("SplitWrappedInterval")) {
    SplitWrappedIntervalDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(
        ctx, dom, SplitWrappedIntervalState(false), "split-wrapped",
        [&](const std::string &lbl, const SplitWrappedIntervalState &st) {
          reportNative(lbl, dom.isBottom(st), st, "split-wrapped",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("KnownBits") ||
      ctx.domSpec.equals_insensitive("TNum")) {
    KnownBitsDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(ctx, dom, KnownBitsState(false), "known-bits",
                       [&](const std::string &lbl, const KnownBitsState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "known-bits",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("SplitWrappedKnownBits")) {
    ReducedSplitWrappedKnownBitsDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(
        ctx, dom, ReducedSplitWrappedKnownBitsState(false),
        "split-wrapped+known-bits",
        [&](const std::string &lbl,
            const ReducedSplitWrappedKnownBitsState &st) {
          reportNative(lbl, dom.isBottom(st), st, "split-wrapped+known-bits",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Congruence")) {
    CongruenceDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(ctx, dom, CongruenceState(false), "congruence",
                       [&](const std::string &lbl, const CongruenceState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "congruence",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Eq")) {
    EqDomain dom(nullptr, ctx.aa, ctx.oracle);
    if (ctx.interprocedural && ctx.errorLocations) {
      runInterproceduralErrorLocations<EqDomain, EqState>(
          ctx.module, ctx.entryFuncs, ctx.errorLois, dom, EqState(false), "eq",
          ctx.reachabilityOnly, ctx.plasmaOpts,
          [&](const std::string &lbl, const EqState &st) {
            reportEqState(lbl, dom, st, ctx.reachabilityOnly);
          },
          ctx.oracle);
    } else if (ctx.interprocedural) {
      EqState state =
          ctx.targetBlock
              ? analyzeInterproceduralTo<EqState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc,
                    *ctx.targetBlock, EqState(false), dom, ctx.plasmaOpts)
              : analyzeInterproceduralToReturn<EqState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc, EqState(false),
                    dom, ctx.plasmaOpts);
      reportEqState(ctx.label, dom, state, ctx.reachabilityOnly);
    } else {
      EqState state =
          ctx.targetBlock
              ? analyzeToWithEqDomain(ctx.targetFunc, *ctx.targetBlock,
                                      EqState(false), ctx.plasmaOpts)
              : analyzeToReturnGeneric(ctx.targetFunc, EqState(false), dom,
                                       ctx.plasmaOpts);
      reportEqState(ctx.label, dom, state, ctx.reachabilityOnly);
    }
    return true;
  }

  if (ctx.domSpec.equals_insensitive("ExplicitValue")) {
    ExplicitValueDomain dom(nullptr, ctx.aa, ctx.oracle);
    if (ctx.interprocedural && ctx.errorLocations) {
      runInterproceduralErrorLocations<ExplicitValueDomain, ExplicitValueState>(
          ctx.module, ctx.entryFuncs, ctx.errorLois, dom,
          ExplicitValueState(false), "explicit value", ctx.reachabilityOnly,
          ctx.plasmaOpts,
          [&](const std::string &lbl, const ExplicitValueState &st) {
            reportExplicitState(lbl, dom, st, ctx.reachabilityOnly);
          },
          ctx.oracle);
    } else if (ctx.interprocedural) {
      ExplicitValueState state =
          ctx.targetBlock
              ? analyzeInterproceduralTo<ExplicitValueState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc,
                    *ctx.targetBlock, ExplicitValueState(false), dom,
                    ctx.plasmaOpts)
              : analyzeInterproceduralToReturn<ExplicitValueState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc,
                    ExplicitValueState(false), dom, ctx.plasmaOpts);
      reportExplicitState(ctx.label, dom, state, ctx.reachabilityOnly);
    } else {
      ExplicitValueState state =
          ctx.targetBlock
              ? analyzeToWithExplicitValueDomain(ctx.targetFunc,
                                                 *ctx.targetBlock,
                                                 ExplicitValueState(false),
                                                 ctx.plasmaOpts)
              : analyzeToReturnGeneric(ctx.targetFunc,
                                       ExplicitValueState(false), dom,
                                       ctx.plasmaOpts);
      reportExplicitState(ctx.label, dom, state, ctx.reachabilityOnly);
    }
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Sign")) {
    SignDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(ctx, dom, SignState(false), "sign",
                       [&](const std::string &lbl, const SignState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "sign",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Uninitialized")) {
    UninitializedDomain dom(nullptr, ctx.aa, ctx.oracle);
    UninitializedState init = dom.top();
    UninitializedDomain::seedGlobalInitializers(init, ctx.module, ctx.oracle);
    runCliNativeDomain(
        ctx, dom, init, "uninitialized",
        [&](const std::string &lbl, const UninitializedState &st) {
          reportNative(lbl, dom.isBottom(st), st, "uninitialized",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Lifetime")) {
    LifetimeDomain dom(nullptr, ctx.aa, ctx.oracle);
    LifetimeState init = dom.top();
    LifetimeDomain::seedGlobals(init, ctx.module, ctx.oracle);
    runCliNativeDomain(ctx, dom, init, "lifetime",
                       [&](const std::string &lbl, const LifetimeState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "lifetime",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  return false;
}

} // namespace plasma
} // namespace lotus
