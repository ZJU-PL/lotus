#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {
std::unique_ptr<Module> memsetModule(LLVMContext &context) {
  return parseModuleChecked(context, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    @a = internal global [8 x i8] zeroinitializer
    @b = internal global [8 x i8] zeroinitializer
    declare void @llvm.memset.p0i8.i64(i8* nocapture writeonly, i8, i64, i1 immarg)
    define void @empty() {
      call void @llvm.memset.p0i8.i64(
        i8* bitcast ([8 x i8]* @a to i8*), i8 0, i64 0, i1 false)
      ret void
    }
    define void @partial() {
      call void @llvm.memset.p0i8.i64(
        i8* bitcast ([8 x i8]* @a to i8*), i8 0, i64 4, i1 false)
      ret void
    }
    define void @offset() {
      call void @llvm.memset.p0i8.i64(
        i8* getelementptr ([8 x i8], [8 x i8]* @a, i64 0, i64 1),
        i8 0, i64 7, i1 false)
      ret void
    }
    define void @unknown_length(i64 %length) {
      call void @llvm.memset.p0i8.i64(
        i8* bitcast ([8 x i8]* @a to i8*), i8 0, i64 %length, i1 false)
      ret void
    }
    define void @two_targets(i1 %choice) {
      %destination = select i1 %choice,
        i8* bitcast ([8 x i8]* @a to i8*),
        i8* bitcast ([8 x i8]* @b to i8*)
      call void @llvm.memset.p0i8.i64(
        i8* %destination, i8 0, i64 8, i1 false)
      ret void
    }
    define void @full() {
      call void @llvm.memset.p0i8.i64(
        i8* bitcast ([8 x i8]* @a to i8*), i8 0, i64 8, i1 false)
      %integer = load i64, i64* bitcast ([8 x i8]* @a to i64*)
      %pointer = load i8*, i8** bitcast ([8 x i8]* @a to i8**)
      ret void
    }
    define void @dynamic(i64 %size) {
      %object = alloca i8, i64 %size
      call void @llvm.memset.p0i8.i64(i8* %object, i8 0, i64 8, i1 false)
      %loaded = load i8, i8* %object
      ret void
    }
    define void @maybe_null(i8* %destination) {
      call void @llvm.memset.p0i8.i64(
        i8* %destination, i8 0, i64 8, i1 false)
      ret void
    }
    define void @volatile_write() {
      call void @llvm.memset.p0i8.i64(
        i8* bitcast ([8 x i8]* @a to i8*), i8 0, i64 8, i1 true)
      ret void
    })IR", "GaugeMemset");
}

GaugeState transfer(const GaugeDomain &domain, Function *function,
                    const GaugeState &state) {
  Transition edge;
  edge.source = &function->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  return domain.post(edge, state);
}

TEST(PlasmaGaugeMemsetParity, ZeroLengthPreservesFactsWithAndWithoutOracle) {
  LLVMContext context;
  auto module = memsetModule(context);
  HeapRegionOracle oracle(*module);
  auto region = oracle.getGlobalRegionId(module->getGlobalVariable("a", true));
  ASSERT_TRUE(region.has_value());
  for (bool useOracle : {false, true}) {
    GaugeDomain domain(nullptr, nullptr, useOracle ? &oracle : nullptr);
    auto state = domain.top();
    const RegionKey cell{*region, 0, 8, false};
    state.regionMemory().strongUpdate(cell, GaugeValue::point(7));
    state.pointerRegionMemory().strongUpdate(
        cell, PointerAbstractValue::singleton(*region));
    auto result = transfer(domain, module->getFunction("empty"), state);
    EXPECT_EQ(result.regionMemory(), state.regionMemory());
    EXPECT_EQ(result.pointerRegionMemory(), state.pointerRegionMemory());
    EXPECT_EQ(result.zeroInitRegions(), state.zeroInitRegions());
    auto *dynamicLength = module->getFunction("unknown_length");
    state.set(dynamicLength->getArg(0), GaugeValue::point(0));
    result = transfer(domain, dynamicLength, state);
    EXPECT_EQ(result.regionMemory(), state.regionMemory());
    EXPECT_EQ(result.pointerRegionMemory(), state.pointerRegionMemory());
    EXPECT_EQ(result.zeroInitRegions(), state.zeroInitRegions());
  }
}

TEST(PlasmaGaugeMemsetParity, PartialOffsetAndUnknownLengthDoNotZeroWholeObjects) {
  LLVMContext context;
  auto module = memsetModule(context);
  HeapRegionOracle oracle(*module);
  GaugeDomain domain(nullptr, nullptr, &oracle);
  auto region = oracle.getGlobalRegionId(module->getGlobalVariable("a", true));
  ASSERT_TRUE(region.has_value());
  for (const char *name : {"partial", "offset", "unknown_length"}) {
    SCOPED_TRACE(name);
    auto state = domain.top();
    const RegionKey cell{*region, 0, 8, false};
    state.regionMemory().strongUpdate(cell, GaugeValue::point(7));
    state.pointerRegionMemory().strongUpdate(
        cell, PointerAbstractValue::singleton(*region));
    auto result = transfer(domain, module->getFunction(name), state);
    EXPECT_FALSE(result.isBottom());
    EXPECT_FALSE(result.zeroInitRegions().count(*region));
    EXPECT_TRUE(result.regionMemory().lookupSmashed(*region).isTop());
    EXPECT_TRUE(result.regionMemory().lookup(cell).isTop());
    EXPECT_TRUE(result.pointerRegionMemory().lookupSmashed(*region).isTop());
    EXPECT_TRUE(result.pointerRegionMemory().lookup(cell).isTop());
  }
}

TEST(PlasmaGaugeMemsetParity, MayTargetsAreHavocedWithoutMarkingBothZero) {
  LLVMContext context;
  auto module = memsetModule(context);
  HeapRegionOracle oracle(*module);
  GaugeDomain domain(nullptr, nullptr, &oracle);
  auto a = oracle.getGlobalRegionId(module->getGlobalVariable("a", true));
  auto b = oracle.getGlobalRegionId(module->getGlobalVariable("b", true));
  ASSERT_TRUE(a && b);
  auto state = domain.top();
  for (uint32_t region : {*a, *b}) {
    state.regionMemory().strongUpdate({region, 0, 8, false}, GaugeValue::point(7));
    state.pointerRegionMemory().setSmashedConstraint(
        region, PointerAbstractValue::singleton(region), 8);
  }
  auto *function = module->getFunction("two_targets");
  auto result = transfer(domain, function, state);
  const auto destination = domain.queryPointer(result, &function->getEntryBlock().front());
  EXPECT_EQ(destination.regionIds.size(), 2u);
  for (uint32_t region : {*a, *b}) {
    EXPECT_FALSE(result.zeroInitRegions().count(region));
    EXPECT_TRUE(result.regionMemory().lookup({region, 0, 8, false}).isTop());
    EXPECT_TRUE(result.regionMemory().lookupSmashed(region).isTop());
    EXPECT_TRUE(result.pointerRegionMemory().lookupSmashed(region, 8).isTop());
  }
}

TEST(PlasmaGaugeMemsetParity, FullObjectZeroPreservesIntegerAndPointerPrecision) {
  LLVMContext context;
  auto module = memsetModule(context);
  lotus::AliasAnalysisWrapper alias(*module, lotus::AAConfig::SparrowAA_NoCtx());
  ASSERT_TRUE(alias.isInitialized());
  HeapRegionOracle oracle(*module, &alias);
  GaugeDomain domain(nullptr, &alias, &oracle);
  auto region = oracle.getGlobalRegionId(module->getGlobalVariable("a", true));
  ASSERT_TRUE(region.has_value());
  ASSERT_TRUE(oracle.isSingleLiveObjectRegion(*region));
  auto *function = module->getFunction("full");
  auto result = transfer(domain, function, domain.top());
  EXPECT_TRUE(result.zeroInitRegions().count(*region));
  EXPECT_EQ(result.regionMemory().lookupSmashed(*region), GaugeValue::point(0));
  EXPECT_TRUE(result.pointerRegionMemory().lookupSmashed(*region).isDefinitelyNull());
  for (const auto &instruction : function->getEntryBlock()) {
    if (instruction.getName() == "integer")
      EXPECT_EQ(domain.queryInterval(result, &instruction), Interval::point(0));
    if (instruction.getName() == "pointer")
      EXPECT_TRUE(domain.queryPointer(result, &instruction).isDefinitelyNull());
  }
}

TEST(PlasmaGaugeMemsetParity, FullObjectCanUseTheTrackedAllocationSize) {
  LLVMContext context;
  auto module = memsetModule(context);
  lotus::AliasAnalysisWrapper alias(*module, lotus::AAConfig::SparrowAA_NoCtx());
  ASSERT_TRUE(alias.isInitialized());
  HeapRegionOracle oracle(*module, &alias);
  GaugeDomain domain(nullptr, &alias, &oracle);
  auto *function = module->getFunction("dynamic");
  auto *allocation = &function->getEntryBlock().front();
  auto region = oracle.getCanonicalAllocationRegionId(*function, *allocation);
  ASSERT_TRUE(region.has_value());
  ASSERT_FALSE(oracle.getConstantObjectSizeBytes(*region).has_value());
  const uint32_t recent = oracle.getOrCreateRecentRegion(*region);
  ASSERT_NE(recent, *region);
  auto state = domain.top();
  state.set(function->getArg(0), GaugeValue::point(8));
  state.regionMemory().setSmashed(recent, GaugeValue::point(0));
  state.pointerRegionMemory().setSmashed(recent, PointerAbstractValue::nullPtr());
  state.zeroInitRegions().insert(recent);
  auto result = transfer(domain, function, state);
  EXPECT_TRUE(result.zeroInitRegions().count(*region));
  EXPECT_EQ(result.regionMemory().lookupSmashed(*region), GaugeValue::point(0));
  auto *load = function->getEntryBlock().getTerminator()->getPrevNode();
  EXPECT_EQ(domain.queryInterval(result, load), Interval::point(0));
  EXPECT_FALSE(result.zeroInitRegions().count(recent));
  EXPECT_TRUE(result.regionMemory().lookupSmashed(recent).isTop());
  EXPECT_TRUE(result.pointerRegionMemory().lookupSmashed(recent).isTop());
}

TEST(PlasmaGaugeMemsetParity, NullableAndVolatileWritesDoNotClaimWholeZero) {
  LLVMContext context;
  auto module = memsetModule(context);
  HeapRegionOracle oracle(*module);
  GaugeDomain domain(nullptr, nullptr, &oracle);
  auto region = oracle.getGlobalRegionId(module->getGlobalVariable("a", true));
  ASSERT_TRUE(region.has_value());
  auto *nullable = module->getFunction("maybe_null");
  auto state = domain.top();
  state.setPointer(nullable->getArg(0), PointerAbstractValue::singleton(
      *region, Interval::point(0), Interval::point(8), true));
  state.regionMemory().strongUpdate({*region, 0, 8, false}, GaugeValue::point(7));
  auto result = transfer(domain, nullable, state);
  EXPECT_FALSE(result.zeroInitRegions().count(*region));
  EXPECT_TRUE(result.regionMemory().lookup({*region, 0, 8, false}).isTop());
  result = transfer(domain, module->getFunction("volatile_write"), state);
  EXPECT_FALSE(result.zeroInitRegions().count(*region));
  EXPECT_TRUE(result.regionMemory().lookup({*region, 0, 8, false}).isTop());
}
} // namespace
