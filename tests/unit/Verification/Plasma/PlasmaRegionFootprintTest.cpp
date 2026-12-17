#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "Verification/SymAbsAI/Core/Foundation/AbstractValue.h"
#include "Verification/SymAbsAI/Utils/PrettyPrinter.h"

#include <gtest/gtest.h>

namespace {
using namespace llvm;
using namespace lotus::unittest;
using symabs_ai::HeapRegionOracle;
using symabs_ai::RegionKey;

TEST(PlasmaRegionFootprint, OverlappingBytesAtNestedCalls) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"(
    @obj = internal global { i32, i32 } zeroinitializer
    define internal void @leaf() {
      %x = getelementptr { i32, i32 }, { i32, i32 }* @obj, i32 0, i32 0
      %y = getelementptr { i32, i32 }, { i32, i32 }* @obj, i32 0, i32 1
      %v = load i32, i32* %x
      store i32 %v, i32* %y
      ret void
    }
    define internal void @wrapper() {
      call void @leaf()
      ret void
    }
    define i32 @main() {
      call void @wrapper()
      %x = load i32, i32* getelementptr ({ i32, i32 }, { i32, i32 }* @obj, i32 0, i32 0)
      ret i32 %x
    }
  )", "NestedEffects");
  auto &main = *m->getFunction("main");
  const auto &call = cast<CallBase>(main.getEntryBlock().front());
  for (auto backend : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(backend);
    auto aa = symabs_ai::createVerificationAliasAnalysis(*m, backend);
    ASSERT_TRUE(aa && aa->getSeaDsaGlobalAnalysis());
    auto &graph = aa->getSeaDsaGlobalAnalysis()->getGraph(main);
    const auto n = graph.numNodes();
    HeapRegionOracle oracle(*m, aa.get());
    auto id = oracle.getGlobalRegionId(m->getNamedGlobal("obj"));
    ASSERT_TRUE(id);
    const auto &fp = oracle.getTransitiveFunctionFootprint(main);
    EXPECT_TRUE(fp.mayRead({*id, 0, 4, false}));
    EXPECT_FALSE(fp.mayRead({*id, 4, 4, false}));
    EXPECT_FALSE(fp.mayModify({*id, 0, 4, false}));
    EXPECT_TRUE(fp.mayModify({*id, 3, 2, false}));
    EXPECT_TRUE(fp.mayModify({*id, -1, 0, true}));
    auto effect = oracle.resolveModRef(call);
    EXPECT_FALSE(effect.modifiesUnknownMemory);
    ASSERT_EQ(effect.modifiedRegions.size(), 1u);
    EXPECT_EQ(effect.modifiedRegions.front(), (RegionKey{*id, 4, 4, true}));
    EXPECT_EQ(graph.numNodes(), n);
  }
}

TEST(PlasmaRegionFootprint, FixedVariableAndZeroLengthWrites) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"(
    @buf = internal global i64 0
    declare void @llvm.memset.p0i8.i64(i8*, i8, i64, i1 immarg)
    define void @main(i64 %n) {
      %p = bitcast i64* @buf to i8*
      call void @llvm.memset.p0i8.i64(i8* %p, i8 0, i64 0, i1 false)
      call void @llvm.memset.p0i8.i64(i8* %p, i8 0, i64 3, i1 false)
      call void @llvm.memset.p0i8.i64(i8* %p, i8 0, i64 %n, i1 false)
      ret void
    }
  )", "MemoryIntrinsicEffects");
  auto &main = *m->getFunction("main");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*m, "seadsa-ci");
  HeapRegionOracle oracle(*m, aa.get());
  const auto *zero = findInst(&main, "p")->getNextNode();
  const auto *fixed = zero->getNextNode();
  const auto *dynamic = fixed->getNextNode();
  const auto none = oracle.resolveModRef(*cast<CallBase>(zero));
  EXPECT_FALSE(none.modifiesUnknownMemory);
  EXPECT_TRUE(none.modifiedRegions.empty());
  const auto three = oracle.resolveModRef(*cast<CallBase>(fixed));
  ASSERT_EQ(three.modifiedRegions.size(), 1u);
  EXPECT_EQ(three.modifiedRegions.front().size, 3u);
  const auto any = oracle.resolveModRef(*cast<CallBase>(dynamic));
  ASSERT_EQ(any.modifiedRegions.size(), 1u);
  EXPECT_TRUE(any.modifiedRegions.front().isWholeObject());
  const auto id = any.modifiedRegions.front().regionId;
  EXPECT_TRUE(oracle.getTransitiveFunctionFootprint(main).mayModify(
      {id, 6, 2, false}));
}

TEST(PlasmaRegionFootprint, CallbackDoesNotReplayMainInitializers) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"(
    @g = internal global i32 5
    @fp = internal global void ()* @callback
    declare void @__VERIFIER_assert(i1)
    define internal void @callback() {
      %x = load i32, i32* @g
      %ok = icmp eq i32 %x, 5
      call void @__VERIFIER_assert(i1 %ok)
      ret void
    }
    define i32 @main() {
      %initial = load i32, i32* @g
      %ok = icmp eq i32 %initial, 5
      call void @__VERIFIER_assert(i1 %ok)
      store i32 0, i32* @g
      %f = load void ()*, void ()** @fp
      call void %f()
      ret i32 0
    }
  )", "CallbackGlobals");
  using namespace lotus::plasma;
  for (const auto engine : {PlasmaEngineKind::Regex, PlasmaEngineKind::Wto}) {
    PlasmaPropertyOptions opts;
    opts.engine = engine;
    auto rep = analyzeInterproceduralProperties(
        *m, {m->getFunction("main")}, {PropertyKind::Assertion}, opts);
    ASSERT_EQ(rep.findings.size(), 2u);
    for (const auto &f : rep.findings) {
      if (f.function == m->getFunction("main"))
        EXPECT_EQ(f.verdict, PropertyVerdict::Safe);
      else
        EXPECT_TRUE(f.verdict == PropertyVerdict::Warning ||
                    f.verdict == PropertyVerdict::Error);
    }
  }
}

TEST(PlasmaRegionFootprint, SymbolicRegionInputsAndOutputs) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"(
    @input = internal global i32 7
    @output = internal global i32 99
    define internal void @copy() {
    entry:
      %value = load i32, i32* @input
      store i32 %value, i32* @output
      ret void
    }
    define i32 @main() {
    entry:
      store i32 23, i32* @input
      call void @copy()
      %result = load i32, i32* @output
      ret i32 %result
    }
  )", "SymbolicRegions");
  using namespace lotus::plasma;
  auto *main = m->getFunction("main");
  for (auto variant : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(variant);
    PlasmaSymAbsOptions opts;
    opts.representAllInstructions = true;
    opts.abstractDomain = "Interval, RegionValues";
    opts.aliasAnalysis = variant;
    opts.useRegionModel = true;
    auto state = analyzeSymAbsInterproceduralToReturn(*m, {main}, *main, opts);
    ASSERT_TRUE(state && !state->isBottom());
    symabs_ai::PrettyPrinter pp(false);
    state->prettyPrint(pp);
    EXPECT_NE(pp.str().find("result -> [23, 23]"), std::string::npos) << pp.str();
  }
}
} // namespace
