#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"

#include "gtest/gtest.h"

namespace {
using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

TEST(PlasmaRegionCallFrame, DistinctReadWriteAndUnusedInputs) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"(
    target datalayout = "e-p:64:64-i64:64"
    %pair = type { i32, i32 }
    define internal i32 @touch(%pair* %pair, i32* %src) {
      %input = load i32, i32* %src
      %dst = getelementptr %pair, %pair* %pair, i32 0, i32 1
      store i32 %input, i32* %dst
      ret i32 %input
    }
    define i32 @main() {
      %buf = alloca %pair
      %left = getelementptr %pair, %pair* %buf, i32 0, i32 0
      %right = getelementptr %pair, %pair* %buf, i32 0, i32 1
      %src = alloca i32
      store i32 13, i32* %left
      store i32 17, i32* %right
      store i32 23, i32* %src
      %v = call i32 @touch(%pair* %buf, i32* %src)
      ret i32 %v
    }
  )", "CallFields");
  auto *main = m->getFunction("main");
  auto *touch = m->getFunction("touch");
  auto *call = cast<CallBase>(findInst(main, "v"));
  auto t = Transition::makeReturnSummary(0, &main->getEntryBlock(), nullptr,
                                         0, 0, touch, call);
  for (const char *variant : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(variant);
    auto aa = symabs_ai::createVerificationAliasAnalysis(*m, variant);
    ASSERT_TRUE(aa);
    HeapRegionOracle oracle(*m, aa.get());
    RegionCallFrame frame(&oracle, t);
    ASSERT_TRUE(frame.interface());
    auto field = [&](StringRef name) {
      auto a = oracle.resolveAccess(*main, call, findInst(main, name), 4);
      EXPECT_TRUE(a.canStrongUpdate());
      return a.targets.at(0);
    };
    auto left = field("left"), right = field("right"), src = field("src");
    ASSERT_EQ(left.regionId, right.regionId);
    EXPECT_FALSE(left.overlaps(right));
    IntervalDomain domain(nullptr, aa.get(), &oracle);
    auto state = domain.top();
    state.regionMemory().strongUpdate(left, Interval::point(13));
    state.regionMemory().strongUpdate(right, Interval::point(17));
    state.regionMemory().strongUpdate(src, Interval::point(23));
    auto input = domain.postCall(t, state);
    auto source = frame.inputKey(src);
    auto destination = frame.inputKey(right);
    ASSERT_TRUE(source);
    ASSERT_TRUE(destination);
    EXPECT_EQ(input.regionMemory().lookup(*source), Interval::point(23));
    EXPECT_EQ(input.regionMemory().lookup(*destination), Interval::point(17));

    // The summary loses the read-only input and writes only the second
    // field. Only its write may reach the caller.
    auto summary = domain.top();
    summary.regionMemory().strongUpdate(*destination, Interval::point(23));
    auto after = domain.postReturn(t, state, summary);
    EXPECT_EQ(after.regionMemory().lookup(src), Interval::point(23));
    EXPECT_EQ(after.regionMemory().lookup(left), Interval::point(13));
    EXPECT_EQ(after.regionMemory().lookup(right), Interval::point(23));
    auto lost = domain.postReturn(t, state, domain.top());
    EXPECT_TRUE(lost.regionMemory().lookup(right).isTop());
    EXPECT_EQ(lost.regionMemory().lookup(left), Interval::point(13));
  }
}

TEST(PlasmaRegionCallFrame, UnknownSideEffectsInvalidateEscapedInputs) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"(
    @state = global i32 0
    declare void @opaque(i32*)
    define void @call_external(i32* %p) {
      call void @opaque(i32* %p)
      ret void
    }
    define i32 @main() {
      %private = alloca i32
      store i32 42, i32* %private
      call void @call_external(i32* @state)
      %v = load i32, i32* @state
      ret i32 %v
    }
  )", "OpaqueFrames");
  auto *main = m->getFunction("main");
  auto *external = m->getFunction("call_external");
  auto *call = cast<CallBase>(findInst(main, "v")->getPrevNode());
  auto t = Transition::makeReturnSummary(0, &main->getEntryBlock(), nullptr,
                                         0, 0, external, call);
  auto aa = symabs_ai::createVerificationAliasAnalysis(*m, "seadsa-ci");
  ASSERT_TRUE(aa);
  HeapRegionOracle oracle(*m, aa.get());
  auto global = oracle.getGlobalRegionId(m->getNamedGlobal("state"));
  auto local = oracle.getCanonicalAllocationRegionId(*main, *findInst(main, "private"));
  ASSERT_TRUE(global && local);
  RegionCallFrame frame(&oracle, t);
  IntervalState::RegionMap before, summary, after;
  RegionKey shared{*global, 0, 4, false};
  RegionKey own{*local, 0, 4, false};
  before.strongUpdate(shared, Interval::point(0));
  before.strongUpdate(own, Interval::point(42));
  frame.merge(before, summary, after);
  EXPECT_TRUE(after.lookup(shared).isTop());
  EXPECT_EQ(after.lookup(own), Interval::point(42));
}

TEST(PlasmaRegionCallFrame, FreshResultDoesNotUseOldCallerContents) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"(
    declare noalias i8* @malloc(i64)
    define internal i32* @make() {
      %raw = call i8* @malloc(i64 4)
      %p = bitcast i8* %raw to i32*
      store i32 7, i32* %p
      ret i32* %p
    }
    define i32 @main() {
      %result = call i32* @make()
      %v = load i32, i32* %result
      ret i32 %v
    }
  )", "NewFrame");
  auto *main = m->getFunction("main");
  auto *make = m->getFunction("make");
  auto *call = cast<CallBase>(findInst(main, "result"));
  auto t = Transition::makeReturnSummary(0, &main->getEntryBlock(), nullptr,
                                         0, 0, make, call);
  for (const char *variant : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(variant);
    auto aa = symabs_ai::createVerificationAliasAnalysis(*m, variant);
    ASSERT_TRUE(aa);
    HeapRegionOracle oracle(*m, aa.get());
    RegionCallFrame frame(&oracle, t);
    ASSERT_TRUE(frame.interface());
    bool sawFresh = false;
    for (const auto &b : frame.interface()->bindings) {
      if (b.effect != SeaDsaRegions::Effect::New)
        continue;
      ASSERT_TRUE(b.actual.key.isValid() && b.formal.key.isValid());
      sawFresh = true;
      EXPECT_FALSE(frame.inputKey(b.actual.key));
      EXPECT_FALSE(frame.preserved(b.actual.key));
      ASSERT_FALSE(b.actual.key.isWholeObject());
      EXPECT_EQ(frame.outputKey(b.formal.key), b.actual.key);

      // In CS the allocating node and the returned node are distinct.
      // A fresh call must not make previous caller aliases point solely to
      // the replacement generation.
      const uint32_t recent = oracle.getOrCreateRecentRegion(b.formal.key.regionId);
      const uint32_t actual = oracle.getOrCreateRecentRegion(b.actual.key.regionId);
      ASSERT_EQ(frame.callerId(recent), actual);
      ASSERT_EQ(frame.calleeId(actual), recent);
      IntervalDomain domain(nullptr, aa.get(), &oracle);
      auto state = domain.top(), summary = domain.top();
      state.setPointer(call, PointerAbstractValue::singleton(actual));
      summary.foldedRecentRegions().insert(recent);
      summary.setPointer(&make->getEntryBlock(),
                         PointerAbstractValue::singleton(recent));
      auto returned = domain.postReturn(t, state, summary);
      EXPECT_TRUE(returned.foldedRecentRegions().count(actual));
      auto pointer = returned.getPointer(call);
      ASSERT_TRUE(pointer);
      EXPECT_EQ(pointer->singleKnownRegionId(), actual);
    }
    EXPECT_TRUE(sawFresh);
  }
}
} // namespace
