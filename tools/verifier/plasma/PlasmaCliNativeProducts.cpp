// PlasmaCliNativeProducts.cpp - Product/partitioned native domain runners for
// lotus-verify-plasma.

#include "PlasmaCliNativeRunner.h"

#include "Verification/Plasma/Domain/Core/PartitioningDomain.h"
#include "Verification/Plasma/Domain/Core/ProductDomain.h"
#include "Verification/Plasma/Domain/Core/ReducedProductDomain.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/Plasma/Domain/Symbolic/TermNumericDomain.h"

namespace lotus {
namespace plasma {

bool runPlasmaCliProductDomains(const PlasmaCliNativeContext &ctx) {
  if (ctx.domSpec.equals_insensitive("IntervalCongruence")) {
    IntervalDomain iDom(nullptr, ctx.aa, ctx.oracle);
    CongruenceDomain cDom(nullptr, ctx.aa, ctx.oracle);
    ReducedNumericCongruenceDomain<IntervalDomain> dom(iDom, cDom);
    using S = ReducedNumericCongruenceDomain<IntervalDomain>::State;
    runCliNativeDomain(ctx, dom, dom.top(), "interval+congruence",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "interval+congruence",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("WrappedCongruence")) {
    WrappedIntervalDomain wDom(nullptr, ctx.aa, ctx.oracle);
    CongruenceDomain cDom(nullptr, ctx.aa, ctx.oracle);
    ReducedNumericCongruenceDomain<WrappedIntervalDomain> dom(wDom, cDom);
    using S = ReducedNumericCongruenceDomain<WrappedIntervalDomain>::State;
    runCliNativeDomain(ctx, dom, dom.top(), "wrapped+congruence",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "wrapped+congruence",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("SplitWrappedCongruence")) {
    SplitWrappedIntervalDomain swDom(nullptr, ctx.aa, ctx.oracle);
    CongruenceDomain cDom(nullptr, ctx.aa, ctx.oracle);
    SplitWrappedCongruenceDomain dom(swDom, cDom);
    using S = SplitWrappedCongruenceDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "split-wrapped+congruence",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "split-wrapped+congruence",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("GaugeCongruence")) {
    GaugeDomain gDom(nullptr, ctx.aa, ctx.oracle);
    CongruenceDomain cDom(nullptr, ctx.aa, ctx.oracle);
    ReducedNumericCongruenceDomain<GaugeDomain> dom(gDom, cDom);
    using S = ReducedNumericCongruenceDomain<GaugeDomain>::State;
    runCliNativeDomain(ctx, dom, dom.top(), "gauge+congruence",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "gauge+congruence", ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("GaugeSplitWrapped")) {
    GaugeDomain gDom(nullptr, ctx.aa, ctx.oracle);
    SplitWrappedIntervalDomain swDom(nullptr, ctx.aa, ctx.oracle);
    GaugeSplitWrappedDomain dom(gDom, swDom);
    using S = GaugeSplitWrappedDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "gauge+split-wrapped",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "gauge+split-wrapped",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("OctagonCongruence")) {
    OctagonDomain oDom(nullptr, ctx.aa, ctx.oracle);
    oDom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    CongruenceDomain cDom(nullptr, ctx.aa, ctx.oracle);
    ReducedNumericCongruenceDomain<OctagonDomain> dom(oDom, cDom);
    using S = ReducedNumericCongruenceDomain<OctagonDomain>::State;
    runCliNativeDomain(ctx, dom, dom.top(), "octagon+congruence",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "octagon+congruence",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("OctagonSplitWrapped")) {
    OctagonDomain oDom(nullptr, ctx.aa, ctx.oracle);
    oDom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    SplitWrappedIntervalDomain swDom(nullptr, ctx.aa, ctx.oracle);
    OctagonSplitWrappedDomain dom(oDom, swDom);
    using S = OctagonSplitWrappedDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "octagon+split-wrapped",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "octagon+split-wrapped",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PackedOctagonSplitWrapped")) {
    PackedOctagonDomain poDom(nullptr, ctx.aa, ctx.oracle);
    poDom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    SplitWrappedIntervalDomain swDom(nullptr, ctx.aa, ctx.oracle);
    PackedOctagonSplitWrappedDomain dom(poDom, swDom);
    using S = PackedOctagonSplitWrappedDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "packed-octagon+split-wrapped",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "packed-octagon+split-wrapped",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("OctagonSplitWrappedKnownBits")) {
    OctagonDomain oDom(nullptr, ctx.aa, ctx.oracle);
    oDom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, ctx.aa, ctx.oracle);
    OctagonSplitWrappedKnownBitsDomain dom(oDom, swkbDom);
    using S = OctagonSplitWrappedKnownBitsDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "octagon+split-wrapped+known-bits",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "octagon+split-wrapped+known-bits",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PackedOctagonSplitWrappedKnownBits")) {
    PackedOctagonDomain poDom(nullptr, ctx.aa, ctx.oracle);
    poDom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, ctx.aa, ctx.oracle);
    PackedOctagonSplitWrappedKnownBitsDomain dom(poDom, swkbDom);
    using S = PackedOctagonSplitWrappedKnownBitsDomain::State;
    runCliNativeDomain(
        ctx, dom, dom.top(), "packed-octagon+split-wrapped+known-bits",
        [&](const std::string &lbl, const S &st) {
          reportNative(lbl, dom.isBottom(st), st.first,
                       "packed-octagon+split-wrapped+known-bits",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("ZoneCongruence")) {
    ZoneDomain zDom(nullptr, ctx.aa, ctx.oracle);
    zDom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    CongruenceDomain cDom(nullptr, ctx.aa, ctx.oracle);
    ReducedNumericCongruenceDomain<ZoneDomain> dom(zDom, cDom);
    using S = ReducedNumericCongruenceDomain<ZoneDomain>::State;
    runCliNativeDomain(ctx, dom, dom.top(), "zone+congruence",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "zone+congruence", ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("ZoneSplitWrapped")) {
    ZoneDomain zDom(nullptr, ctx.aa, ctx.oracle);
    zDom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    SplitWrappedIntervalDomain swDom(nullptr, ctx.aa, ctx.oracle);
    ZoneSplitWrappedDomain dom(zDom, swDom);
    using S = ZoneSplitWrappedDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "zone+split-wrapped",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "zone+split-wrapped",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PackedZoneSplitWrapped")) {
    PackedZoneDomain pzDom(nullptr, ctx.aa, ctx.oracle);
    pzDom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    SplitWrappedIntervalDomain swDom(nullptr, ctx.aa, ctx.oracle);
    PackedZoneSplitWrappedDomain dom(pzDom, swDom);
    using S = PackedZoneSplitWrappedDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "packed-zone+split-wrapped",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "packed-zone+split-wrapped",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("ZoneSplitWrappedKnownBits")) {
    ZoneDomain zDom(nullptr, ctx.aa, ctx.oracle);
    zDom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, ctx.aa, ctx.oracle);
    ZoneSplitWrappedKnownBitsDomain dom(zDom, swkbDom);
    using S = ZoneSplitWrappedKnownBitsDomain::State;
    runCliNativeDomain(ctx, dom, dom.top(), "zone+split-wrapped+known-bits",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.first,
                                      "zone+split-wrapped+known-bits",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PackedZoneSplitWrappedKnownBits")) {
    PackedZoneDomain pzDom(nullptr, ctx.aa, ctx.oracle);
    pzDom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, ctx.aa, ctx.oracle);
    PackedZoneSplitWrappedKnownBitsDomain dom(pzDom, swkbDom);
    using S = PackedZoneSplitWrappedKnownBitsDomain::State;
    runCliNativeDomain(
        ctx, dom, dom.top(), "packed-zone+split-wrapped+known-bits",
        [&](const std::string &lbl, const S &st) {
          reportNative(lbl, dom.isBottom(st), st.first,
                       "packed-zone+split-wrapped+known-bits",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("SignExplicitValue")) {
    ReducedSignExplicitValueDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(
        ctx, dom, ReducedSignExplicitValueState(false), "sign+explicit-value",
        [&](const std::string &lbl, const ReducedSignExplicitValueState &st) {
          reportNative(lbl, dom.isBottom(st), st, "sign+explicit-value",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("TermSplitWrapped")) {
    EqDomain eqDom(nullptr, ctx.aa, ctx.oracle);
    SplitWrappedIntervalDomain swDom(nullptr, ctx.aa, ctx.oracle);
    TermNumericDomain<SplitWrappedIntervalDomain> dom(eqDom, swDom);
    using S = TermNumericDomain<SplitWrappedIntervalDomain>::State;
    runCliNativeDomain(ctx, dom, dom.top(), "term+split-wrapped",
                       [&](const std::string &lbl, const S &st) {
                         reportNative(lbl, dom.isBottom(st), st.second,
                                      "term+split-wrapped",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PartitionedInterval")) {
    IntervalDomain baseDom(nullptr, ctx.aa, ctx.oracle);
    PartitionedIntervalDomain dom(baseDom, ctx.plasmaOpts.maxPartitions, true,
                                  ctx.plasmaOpts.maxPartitionKeyVars);
    runCliNativeDomain(
        ctx, dom, dom.top(), "partitioned-interval",
        [&](const std::string &lbl, const PartitionedIntervalState &st) {
          reportNative(lbl, dom.isBottom(st), st, "partitioned-interval",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PartitionedSplitWrapped")) {
    SplitWrappedIntervalDomain baseDom(nullptr, ctx.aa, ctx.oracle);
    PartitionedSplitWrappedDomain dom(baseDom, ctx.plasmaOpts.maxPartitions,
                                      true, ctx.plasmaOpts.maxPartitionKeyVars);
    runCliNativeDomain(
        ctx, dom, dom.top(), "partitioned-split-wrapped",
        [&](const std::string &lbl, const PartitionedSplitWrappedState &st) {
          reportNative(lbl, dom.isBottom(st), st, "partitioned-split-wrapped",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  return false;
}

} // namespace plasma
} // namespace lotus
