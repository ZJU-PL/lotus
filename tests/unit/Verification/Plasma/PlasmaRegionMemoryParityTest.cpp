#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"
#include "gtest/gtest.h"

using lotus::plasma::Interval;
using lotus::plasma::IntervalRegionOps;
using symabs_ai::RegionKey;
using Memory = symabs_ai::RegionMemoryMap<Interval, IntervalRegionOps>;
namespace {
auto intersection = [](const Interval &a, const Interval &b) {
  return a.intersect(b);
};

TEST(PlasmaRegionMemoryParity, MeetPreservesEveryInputCellBeyondWriteBudget) {
  Memory a, b;
  for (unsigned i = 0; i < 100; ++i) {
    a.strongUpdate({1, static_cast<int64_t>(4 * i), 4, false}, {0, 10, false});
    b.strongUpdate({2, static_cast<int64_t>(4 * i), 4, false}, {5, 20, false});
  }
  auto before = symabs_ai::regionMemoryEvictionCounter();
  auto met = a;
  met.meetWithFn(b, intersection);
  EXPECT_EQ(met.entries().size(), 200u);
  EXPECT_TRUE(met.leq(a));
  EXPECT_TRUE(met.leq(b));
  EXPECT_EQ(symabs_ai::regionMemoryEvictionCounter(), before);
  auto joined = met;
  joined.joinWith(met);
  EXPECT_EQ(joined, met);
  auto widened = met;
  widened.widenWith(met);
  EXPECT_EQ(widened, met);
  auto again = met;
  again.meetWithFn(met, intersection);
  EXPECT_EQ(again, met);
}

TEST(PlasmaRegionMemoryParity, TypedSummaryConjunctionAndWidthAgnosticReduction) {
  Memory a, b;
  a.setSmashed(1, {0, 10, false}, 4);
  b.setSmashed(1, {20, 30, false}, 8);
  auto met = a;
  met.meetWithFn(b, intersection);
  EXPECT_EQ(met.smashedEntries().size(), 2u);
  EXPECT_EQ(met.lookup({1, 0, 4, false}), (Interval{0, 10, false}));
  EXPECT_EQ(met.lookup({1, 0, 8, false}), (Interval{20, 30, false}));
  EXPECT_TRUE(met.lookup({1, 0, 2, false}).isTop());
  EXPECT_TRUE(met.lookup({1, -1, 0, true}).isTop());
  EXPECT_TRUE(met.leq(a));
  EXPECT_TRUE(met.leq(b));
  auto reverse = b;
  reverse.meetWithFn(a, intersection);
  EXPECT_EQ(met, reverse);
  Memory generic;
  generic.setSmashed(1, {5, 25, false}, 0);
  met.meetWithFn(generic, intersection);
  EXPECT_EQ(met.lookup({1, 0, 4, false}), (Interval{5, 10, false}));
  EXPECT_EQ(met.lookup({1, 0, 8, false}), (Interval{20, 25, false}));
  EXPECT_EQ(met.lookup({1, 0, 2, false}), (Interval{5, 25, false}));
  EXPECT_TRUE(met.leq(generic));
}

TEST(PlasmaRegionMemoryParity, RefinementDoesNotBehaveLikeAStore) {
  Memory state;
  state.setSmashed(1, {0, 10, false}, 4);
  state.strongUpdate({1, 0, 4, false}, {2, 8, false});
  const auto before = state;
  state.refineCellWithFn({1, 0, 4, false}, {4, 6, false}, intersection);
  EXPECT_EQ(state.lookup({1, 0, 4, false}), (Interval{4, 6, false}));
  EXPECT_EQ(state.lookup({1, 4, 4, false}), (Interval{0, 10, false}));
  EXPECT_TRUE(state.leq(before));
  state.refineSmashedWithFn(1, 4, {5, 9, false}, intersection);
  EXPECT_EQ(state.lookup({1, 0, 4, false}), (Interval{5, 6, false}));
  EXPECT_EQ(state.lookup({1, 4, 4, false}), (Interval{5, 9, false}));
  state.strongUpdate({1, 0, 1, false}, Interval::point(7));
  EXPECT_TRUE(state.lookup({1, 0, 4, false}).isTop());
  EXPECT_TRUE(state.lookupSmashed(1, 4).isTop());
}

TEST(PlasmaRegionMemoryParity, CopiesRestoreAllWidthsAndExactCells) {
  Memory source, destination;
  source.setSmashedConstraint(1, {0, 10, false}, 4);
  source.setSmashedConstraint(1, {20, 30, false}, 8);
  source.refineCellWithFn({1, 0, 4, false}, Interval::point(5), intersection);
  destination.strongUpdate({1, 0, 4, false}, Interval::point(99));
  destination.strongUpdate({2, 0, 4, false}, Interval::point(42));
  destination.copyRegionFrom(source, 1);
  EXPECT_EQ(destination.lookup({1, 0, 4, false}), Interval::point(5));
  EXPECT_EQ(destination.lookup({1, 8, 8, false}), (Interval{20, 30, false}));
  EXPECT_EQ(destination.lookup({2, 0, 4, false}), Interval::point(42));
  EXPECT_TRUE(destination.leq(source));
  destination.copyRegionFrom(destination, 1);
  EXPECT_EQ(destination.lookup({1, 0, 4, false}), Interval::point(5));
}

TEST(PlasmaRegionMemoryParity, SummaryAndCellLatticeLaws) {
  std::vector<Memory> states(1);
  for (unsigned width : {0u, 1u, 4u, 8u})
    for (const Interval &value :
         {Interval::point(0), Interval{0, 2, false}, Interval{1, 3, false}}) {
      Memory state;
      state.setSmashed(1, value, width);
      states.push_back(state);
      if (width) {
        state.refineCellWithFn({1, 0, width, false}, Interval::point(1),
                               intersection);
        states.push_back(state);
      }
    }
  for (const auto &a : states)
    for (const auto &b : states) {
      auto joined = a;
      joined.joinWith(b);
      auto reversed = b;
      reversed.joinWith(a);
      EXPECT_TRUE(a.leq(joined));
      EXPECT_TRUE(b.leq(joined));
      EXPECT_EQ(joined, reversed);
      auto widened = a;
      widened.widenWith(b);
      EXPECT_TRUE(a.leq(widened));
      EXPECT_TRUE(b.leq(widened));
      auto met = a;
      met.meetWithFn(b, intersection);
      auto reverseMeet = b;
      reverseMeet.meetWithFn(a, intersection);
      EXPECT_TRUE(met.leq(a));
      EXPECT_TRUE(met.leq(b));
      EXPECT_EQ(met, reverseMeet);
    }
}

TEST(PlasmaRegionMemoryParity,
     FoldingAnUnknownRecentObjectInvalidatesGlobalSummary) {
  Memory state;
  state.setSmashed(1, Interval::point(0), 4);
  state.strongUpdate({2, 0, 4, false}, Interval::point(1));
  state.foldRecentToSummary(2, 1);
  EXPECT_TRUE(state.lookupSmashed(1, 4).isTop());
  EXPECT_EQ(state.lookup({1, 0, 4, true}), (Interval{0, 1, false}));
  EXPECT_TRUE(state.lookup({2, 0, 4, false}).isTop());
}

TEST(PlasmaRegionMemoryParity, EffectiveLookupConjoinsWidenedCellsAndSummaries) {
  const RegionKey cell{1, 0, 4, false};
  Memory previous, next;
  previous.setSmashed(1, {-1, 1, false}, 4);
  previous.refineCellWithFn(cell, Interval::point(0), intersection);
  next.setSmashed(1, {-1, 1, false}, 4);
  next.refineCellWithFn(cell, {0, 1, false}, intersection);
  previous.widenWith(next);
  EXPECT_EQ(previous.lookup(cell), (Interval{0, 1, false}));
  auto identity = previous;
  identity.meetWithFn(Memory{}, intersection);
  EXPECT_TRUE(previous.leq(identity));
  EXPECT_TRUE(identity.leq(previous));

  Memory direct;
  direct.setSmashedConstraint(1, {0, 10, false}, 4);
  direct.setSmashedConstraint(1, {5, 20, false}, 0);
  EXPECT_EQ(direct.lookup(cell), (Interval{5, 10, false}));
  EXPECT_EQ(direct.lookupSmashed(1, 4), (Interval{5, 10, false}));
  auto normalized = direct;
  normalized.meetWithFn(Memory{}, intersection);
  EXPECT_TRUE(direct.leq(normalized));
  EXPECT_TRUE(normalized.leq(direct));
}

TEST(PlasmaRegionMemoryParity, TypedSummariesRespectAccessAlignment) {
  Memory state;
  state.setSmashed(1, Interval::point(0));
  state.strongUpdate({1, 4, 4, false}, Interval::point(1));
  EXPECT_EQ(state.lookup({1, 0, 4, false}), (Interval{0, 1, false}));
  // This little-endian load can be 16777216: it straddles the changed word.
  EXPECT_TRUE(state.lookup({1, 1, 4, false}).isTop());
  EXPECT_TRUE(state.lookup({1, -1, 4, true}).isTop());
  state.strongUpdate({1, 5, 4, false}, Interval::point(2));
  EXPECT_TRUE(state.lookupSmashed(1, 4).isTop());
  EXPECT_TRUE(state.lookup({1, 4, 4, false}).isTop());

  state.setSmashed(1, Interval::point(5), 1);
  EXPECT_EQ(state.lookup({1, -1, 1, true}), Interval::point(5));
  state.weakUpdate({1, -1, 1, true}, Interval::point(9));
  EXPECT_EQ(state.lookup({1, 7, 1, false}), (Interval{5, 9, false}));
  EXPECT_TRUE(state.lookup({1, 0, 4, false}).isTop());
}

TEST(PlasmaRegionMemoryParity, SummaryLoadsContainConcreteBytesAfterStores) {
  for (unsigned writeWidth : {1u, 2u, 4u})
    for (unsigned writeOffset = 0; writeOffset != 12; ++writeOffset)
      for (int64_t value : {-1, 0, 1, 17}) {
        SCOPED_TRACE(writeWidth);
        SCOPED_TRACE(writeOffset);
        SCOPED_TRACE(value);
        Memory memory;
        memory.setSmashed(1, Interval::point(0));
        memory.strongUpdate({1, writeOffset, writeWidth, false},
                            Interval::point(value));
        std::vector<uint8_t> bytes(16, 0);
        for (unsigned byte = 0; byte != writeWidth; ++byte)
          bytes[writeOffset + byte] =
              static_cast<uint64_t>(value) >> (8 * byte);
        for (unsigned readWidth : {1u, 2u, 4u})
          for (unsigned readOffset = 0; readOffset + readWidth <= bytes.size();
               ++readOffset) {
            uint64_t bits = 0;
            for (unsigned byte = 0; byte != readWidth; ++byte)
              bits |= static_cast<uint64_t>(bytes[readOffset + byte])
                      << (8 * byte);
            const int64_t concrete =
                (bits & (uint64_t{1} << (8 * readWidth - 1)))
                    ? static_cast<int64_t>(bits) -
                          (int64_t{1} << (8 * readWidth))
                    : static_cast<int64_t>(bits);
            const auto abstract =
                memory.lookup({1, readOffset, readWidth, false});
            EXPECT_FALSE(abstract.isBottom());
            EXPECT_TRUE(!abstract.lo || *abstract.lo <= concrete);
            EXPECT_TRUE(!abstract.hi || concrete <= *abstract.hi);
          }
      }
}

TEST(PlasmaRegionMemoryParity, CrossWidthConstantReconstructionAllCarriers) {
  // 1. Narrow constant read inside wide constant write across carriers.
  {
    Memory mem;
    mem.strongUpdate({1, 0, 8, false}, Interval::point(0x1122334455667788LL));
    EXPECT_EQ(mem.lookup({1, 0, 1, false}), Interval::point(-120)); // 0x88 signed i8
    EXPECT_EQ(mem.lookup({1, 4, 4, false}), Interval::point(0x11223344));
  }
  {
    symabs_ai::RegionMemoryMap<lotus::plasma::ExplicitValue,
                               lotus::plasma::ExplicitRegionOps>
        mem;
    mem.strongUpdate({1, 0, 8, false},
                     lotus::plasma::ExplicitValue::constant(0x1122334400000000LL));
    EXPECT_EQ(mem.lookup({1, 0, 4, false}),
              lotus::plasma::ExplicitValue::constant(llvm::APInt(32, 0)));
    EXPECT_EQ(mem.lookup({1, 4, 4, false}),
              lotus::plasma::ExplicitValue::constant(
                  llvm::APInt(32, 0x11223344u)));
  }
  {
    symabs_ai::RegionMemoryMap<lotus::plasma::SplitWrappedInterval,
                               lotus::plasma::SplitWrappedIntervalRegionOps>
        mem;
    mem.strongUpdate({1, 0, 4, false},
                     lotus::plasma::SplitWrappedInterval::point(0x00ff0080u, 32));
    EXPECT_EQ(mem.lookup({1, 0, 1, false}),
              lotus::plasma::SplitWrappedInterval::point(0x80u, 8));
    EXPECT_EQ(mem.lookup({1, 2, 2, false}),
              lotus::plasma::SplitWrappedInterval::point(0x00ffu, 16));
  }
  {
    symabs_ai::RegionMemoryMap<lotus::plasma::KnownBitsValue,
                               lotus::plasma::KnownBitsRegionOps>
        mem;
    mem.strongUpdate({1, 0, 4, false},
                     lotus::plasma::KnownBitsValue::constant(0x12345678u, 32));
    EXPECT_EQ(mem.lookup({1, 1, 2, false}),
              lotus::plasma::KnownBitsValue::constant(0x3456u, 16));
  }
  {
    symabs_ai::RegionMemoryMap<lotus::plasma::Congruence,
                               lotus::plasma::CongruenceRegionOps>
        mem;
    mem.strongUpdate({1, 0, 4, false},
                     lotus::plasma::Congruence::constant(0x00030005LL));
    EXPECT_EQ(mem.lookup({1, 0, 2, false}),
              lotus::plasma::Congruence::constant(5));
    EXPECT_EQ(mem.lookup({1, 2, 2, false}),
              lotus::plasma::Congruence::constant(3));
  }
  {
    symabs_ai::RegionMemoryMap<lotus::plasma::PointerAbstractValue,
                               lotus::plasma::PointerRegionOps>
        mem;
    mem.strongUpdate({1, 0, 8, false},
                     lotus::plasma::PointerAbstractValue::nullPtr());
    EXPECT_EQ(mem.lookup({1, 0, 4, false}),
              lotus::plasma::PointerAbstractValue::nullPtr());
    EXPECT_EQ(mem.lookup({1, 4, 4, false}),
              lotus::plasma::PointerAbstractValue::nullPtr());
  }
  {
    symabs_ai::RegionMemoryMap<lotus::plasma::SignValue,
                               lotus::plasma::SignRegionOps>
        mem;
    mem.strongUpdate({1, 0, 8, false}, lotus::plasma::SignValue::eqz());
    EXPECT_EQ(mem.lookup({1, 0, 4, false}), lotus::plasma::SignValue::eqz());
  }
  {
    symabs_ai::RegionMemoryMap<lotus::plasma::NonZeroFact,
                               lotus::plasma::NonZeroRegionOps>
        mem;
    mem.strongUpdate({1, 0, 8, false}, lotus::plasma::NonZeroFact::Zero);
    EXPECT_EQ(mem.lookup({1, 4, 4, false}), lotus::plasma::NonZeroFact::Zero);
  }

  // 2. Wide constant assembly from contiguous narrow cells + straddling assembly
  // + missing-byte Top guard.
  Memory wideMem;
  wideMem.strongUpdate({1, 0, 2, false}, Interval::point(0x0201));
  wideMem.strongUpdate({1, 2, 2, false}, Interval::point(0x0403));
  EXPECT_EQ(wideMem.lookup({1, 0, 4, false}), Interval::point(0x04030201));
  EXPECT_EQ(wideMem.lookup({1, 1, 2, false}), Interval::point(0x0302));

  Memory partialMem;
  partialMem.strongUpdate({1, 0, 2, false}, Interval::point(0x0201));
  partialMem.strongUpdate({1, 3, 1, false}, Interval::point(0x04));
  EXPECT_TRUE(partialMem.lookup({1, 0, 4, false}).isTop());
}

TEST(PlasmaRegionMemoryParity,
     CrossWidthIntervalReconstructionAndNegativeGuards) {
  // Narrow from wide signed/high-zero interval (Interval and GaugeValue).
  Memory mem;
  mem.strongUpdate({1, 0, 4, false}, Interval{-10, 50, false});
  EXPECT_EQ(mem.lookup({1, 0, 2, false}), (Interval{-10, 50, false}));

  mem.strongUpdate({2, 0, 4, false}, Interval{0, 500, false});
  EXPECT_EQ(mem.lookup({2, 2, 2, false}), Interval::point(0));

  // Negative guard: 4-byte value can overflow signed i16 at offset 0 -> Top.
  mem.strongUpdate({3, 0, 4, false}, Interval{-40000, 10, false});
  EXPECT_TRUE(mem.lookup({3, 0, 2, false}).isTop());

  // Wide 4-byte read assembled from adjacent non-overlapping sub-intervals.
  Memory joinMem;
  joinMem.strongUpdate({4, 0, 2, false}, Interval{1, 3, false});
  joinMem.strongUpdate({4, 2, 2, false}, Interval{2, 4, false});
  EXPECT_EQ(joinMem.lookup({4, 0, 4, false}),
            (Interval{(int64_t{2} << 16) + 1, (int64_t{4} << 16) + 3, false}));

  // GaugeValue signed interval carrier.
  symabs_ai::RegionMemoryMap<lotus::plasma::GaugeValue,
                             lotus::plasma::GaugeRegionOps>
      gmem;
  gmem.strongUpdate({1, 0, 2, false},
                    lotus::plasma::GaugeValue::fromInterval({1, 2, false}));
  gmem.strongUpdate({1, 2, 2, false},
                    lotus::plasma::GaugeValue::fromInterval({3, 5, false}));
  EXPECT_EQ(gmem.lookup({1, 0, 4, false}),
            lotus::plasma::GaugeValue::fromInterval(
                {(int64_t{3} << 16) + 1, (int64_t{5} << 16) + 2, false}));
}
} // namespace
