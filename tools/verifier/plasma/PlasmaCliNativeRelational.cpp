// PlasmaCliNativeRelational.cpp - Relational native domain runners for
// lotus-verify-plasma.

#include "PlasmaCliNativeRunner.h"

#include "Verification/Plasma/Domain/Core/MemoryValueDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDomains.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"

#include <utility>

namespace lotus {
namespace plasma {

bool runPlasmaCliRelationalDomains(const PlasmaCliNativeContext &ctx) {
  if (ctx.domSpec.equals_insensitive("BVSOctagon") ||
      ctx.domSpec.equals_insensitive("BVS") ||
      ctx.domSpec.equals_insensitive("BVS(OCT)")) {
    OctagonDomain base(nullptr, ctx.aa, ctx.oracle);
    base.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    BVS<OctagonDomain> dom(std::move(base));
    runCliNativeDomain(ctx, dom, dom.top(), "bvs-octagon",
                       [&](const std::string &lbl, const OctagonState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "bvs-octagon",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("BVSFD2Octagon") ||
      ctx.domSpec.equals_insensitive("BVSFD4Octagon") ||
      ctx.domSpec.equals_insensitive("BVSFD8Octagon") ||
      ctx.domSpec.equals_insensitive("BVSFD2") ||
      ctx.domSpec.equals_insensitive("BVSFD4") ||
      ctx.domSpec.equals_insensitive("BVSFD8") ||
      ctx.domSpec.equals_insensitive("BVSFD2(OCT)") ||
      ctx.domSpec.equals_insensitive("BVSFD4(OCT)") ||
      ctx.domSpec.equals_insensitive("BVSFD8(OCT)")) {
    OctagonDomain base(nullptr, ctx.aa, ctx.oracle);
    base.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    const std::size_t k = (ctx.domSpec.equals_insensitive("BVSFD8Octagon") ||
                           ctx.domSpec.equals_insensitive("BVSFD8") ||
                           ctx.domSpec.equals_insensitive("BVSFD8(OCT)"))
                              ? 8
                              : ((ctx.domSpec.equals_insensitive("BVSFD4Octagon") ||
                                  ctx.domSpec.equals_insensitive("BVSFD4") ||
                                  ctx.domSpec.equals_insensitive("BVSFD4(OCT)"))
                                     ? 4
                                     : 2);
    if (k == 2) {
      BVSFD<OctagonDomain, 2> dom(std::move(base));
      runCliNativeDomain(ctx, dom, dom.top(), "bvsfd2-octagon",
                         [&](const std::string &lbl, const auto &st) {
                           reportNative(lbl, dom.isBottom(st), st,
                                        "bvsfd2-octagon", ctx.reachabilityOnly);
                         });
    } else if (k == 4) {
      BVSFD<OctagonDomain, 4> dom(std::move(base));
      runCliNativeDomain(ctx, dom, dom.top(), "bvsfd4-octagon",
                         [&](const std::string &lbl, const auto &st) {
                           reportNative(lbl, dom.isBottom(st), st,
                                        "bvsfd4-octagon", ctx.reachabilityOnly);
                         });
    } else {
      BVSFD<OctagonDomain, 8> dom(std::move(base));
      runCliNativeDomain(ctx, dom, dom.top(), "bvsfd8-octagon",
                         [&](const std::string &lbl, const auto &st) {
                           reportNative(lbl, dom.isBottom(st), st,
                                        "bvsfd8-octagon", ctx.reachabilityOnly);
                         });
    }
    return true;
  }

  if (ctx.domSpec.equals_insensitive("BVSZone")) {
    ZoneDomain base(nullptr, ctx.aa, ctx.oracle);
    base.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    BVS<ZoneDomain> dom(std::move(base));
    runCliNativeDomain(ctx, dom, dom.top(), "bvs-zone",
                       [&](const std::string &lbl, const ZoneState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "bvs-zone",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("BVSFD2Zone") ||
      ctx.domSpec.equals_insensitive("BVSFD4Zone")) {
    ZoneDomain base(nullptr, ctx.aa, ctx.oracle);
    base.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    if (ctx.domSpec.equals_insensitive("BVSFD4Zone")) {
      BVSFD<ZoneDomain, 4> dom(std::move(base));
      runCliNativeDomain(ctx, dom, dom.top(), "bvsfd4-zone",
                         [&](const std::string &lbl, const auto &st) {
                           reportNative(lbl, dom.isBottom(st), st, "bvsfd4-zone",
                                        ctx.reachabilityOnly);
                         });
    } else {
      BVSFD<ZoneDomain, 2> dom(std::move(base));
      runCliNativeDomain(ctx, dom, dom.top(), "bvsfd2-zone",
                         [&](const std::string &lbl, const auto &st) {
                           reportNative(lbl, dom.isBottom(st), st, "bvsfd2-zone",
                                        ctx.reachabilityOnly);
                         });
    }
    return true;
  }

  if (ctx.domSpec.equals_insensitive("BVME") ||
      ctx.domSpec.equals_insensitive("BVI") ||
      ctx.domSpec.equals_insensitive("BVMI")) {
    const auto endian = ctx.module.getDataLayout().isBigEndian()
                            ? BitVectorMemoryEndianness::Big
                            : BitVectorMemoryEndianness::Little;
    if (ctx.domSpec.equals_insensitive("BVME")) {
      BVME dom(endian);
      runCliNativeDomain(ctx, dom, dom.top(), "bvme",
                         [&](const std::string &lbl, const auto &st) {
                           if (ctx.reachabilityOnly)
                             llvm::outs() << lbl
                                          << (dom.isBottom(st)
                                                  ? " is not reachable\n"
                                                  : " is reachable\n");
                           else {
                             llvm::outs() << lbl << ": state (bvme domain)\n";
                             dom.print(llvm::outs(), st);
                           }
                         });
    } else if (ctx.domSpec.equals_insensitive("BVI")) {
      BVI dom;
      runCliNativeDomain(ctx, dom, dom.top(), "bvi",
                         [&](const std::string &lbl, const auto &st) {
                           if (ctx.reachabilityOnly)
                             llvm::outs() << lbl
                                          << (dom.isBottom(st)
                                                  ? " is not reachable\n"
                                                  : " is reachable\n");
                           else {
                             llvm::outs() << lbl << ": state (bvi domain)\n";
                             dom.print(llvm::outs(), st);
                           }
                         });
    } else {
      BVMI dom(endian);
      runCliNativeDomain(ctx, dom, dom.top(), "bvmi",
                         [&](const std::string &lbl, const auto &st) {
                           if (ctx.reachabilityOnly)
                             llvm::outs() << lbl
                                          << (dom.isBottom(st)
                                                  ? " is not reachable\n"
                                                  : " is reachable\n");
                           else {
                             llvm::outs() << lbl << ": state (bvmi domain)\n";
                             dom.print(llvm::outs(), st);
                           }
                         });
    }
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Octagon") ||
      ctx.domSpec.equals_insensitive("both")) {
    OctagonDomain dom(nullptr, ctx.aa, ctx.oracle);
    dom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    if (ctx.interprocedural && ctx.errorLocations) {
      runInterproceduralErrorLocations<OctagonDomain, OctagonState>(
          ctx.module, ctx.entryFuncs, ctx.errorLois, dom, OctagonState(false),
          "octagon", ctx.reachabilityOnly, ctx.plasmaOpts,
          [&](const std::string &lbl, const OctagonState &st) {
            reportNative(lbl, dom.isBottom(st), st, "octagon",
                         ctx.reachabilityOnly);
          },
          ctx.oracle);
    } else if (ctx.interprocedural) {
      OctagonState state =
          ctx.targetBlock
              ? analyzeInterproceduralTo<OctagonState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc,
                    *ctx.targetBlock, OctagonState(false), dom, ctx.plasmaOpts)
              : analyzeInterproceduralToReturn<OctagonState>(
                    ctx.module, ctx.entryFuncs, ctx.targetFunc,
                    OctagonState(false), dom, ctx.plasmaOpts);
      reportNative(ctx.label, dom.isBottom(state), state, "octagon",
                   ctx.reachabilityOnly);
    } else {
      OctagonState state =
          ctx.targetBlock
              ? analyzeToWithOctagonDomain(ctx.targetFunc, *ctx.targetBlock,
                                           OctagonState(false), ctx.plasmaOpts)
              : analyzeToReturnWithOctagonDomain(
                    ctx.targetFunc, OctagonState(false), ctx.plasmaOpts);
      reportNative(ctx.label, dom.isBottom(state), state, "octagon",
                   ctx.reachabilityOnly);
    }
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PackedOctagon")) {
    PackedOctagonDomain dom(nullptr, ctx.aa, ctx.oracle);
    dom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    runCliNativeDomain(
        ctx, dom, PackedOctagonState(false), "packed-octagon",
        [&](const std::string &lbl, const PackedOctagonState &st) {
          reportNative(lbl, dom.isBottom(st), st, "packed-octagon",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Gauge")) {
    GaugeDomain dom(nullptr, ctx.aa, ctx.oracle);
    runCliNativeDomain(ctx, dom, GaugeState(false), "gauge",
                       [&](const std::string &lbl, const GaugeState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "gauge",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("MemoryPackedOctagon")) {
    PackedOctagonDomain baseDom(nullptr, ctx.aa, ctx.oracle);
    baseDom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    MemoryPackedOctagonDomain dom(std::move(baseDom), ctx.oracle, ctx.aa);
    runCliNativeDomain(
        ctx, dom, dom.top(), "memory-packed-octagon",
        [&](const std::string &lbl, const MemoryPackedOctagonState &st) {
          reportNative(lbl, dom.isBottom(st), st.base, "memory-packed-octagon",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("Zone")) {
    ZoneDomain dom(nullptr, ctx.aa, ctx.oracle);
    dom.setMaxRelationalVars(ctx.plasmaOpts.maxRelationalVars);
    runCliNativeDomain(ctx, dom, ZoneState(false), "zone",
                       [&](const std::string &lbl, const ZoneState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "zone",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("PackedZone")) {
    PackedZoneDomain dom(nullptr, ctx.aa, ctx.oracle);
    dom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    runCliNativeDomain(ctx, dom, PackedZoneState(false), "packed-zone",
                       [&](const std::string &lbl, const PackedZoneState &st) {
                         reportNative(lbl, dom.isBottom(st), st, "packed-zone",
                                      ctx.reachabilityOnly);
                       });
    return true;
  }

  if (ctx.domSpec.equals_insensitive("MemoryPackedZone")) {
    PackedZoneDomain baseDom(nullptr, ctx.aa, ctx.oracle);
    baseDom.setMaxPackSize(ctx.plasmaOpts.maxPackSize);
    MemoryPackedZoneDomain dom(std::move(baseDom), ctx.oracle, ctx.aa);
    runCliNativeDomain(
        ctx, dom, dom.top(), "memory-packed-zone",
        [&](const std::string &lbl, const MemoryPackedZoneState &st) {
          reportNative(lbl, dom.isBottom(st), st.base, "memory-packed-zone",
                       ctx.reachabilityOnly);
        });
    return true;
  }

  return false;
}

} // namespace plasma
} // namespace lotus
