#include "llvm/IR/IntrinsicInst.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "TestUtils/LLVMHelpers.h"
#include "Verification/Sifa/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Sifa/Domain/Symbolic/EqDomain.h"
#include "Verification/Sifa/Domain/Numeric/WrappedIntervalDomain.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::sifa;
using namespace lotus::unittest;

namespace {
class SifaMemoryCallParity : public testing::Test {
protected:
  LLVMContext context;
  std::unique_ptr<Module> module;
  std::unique_ptr<HeapRegionOracle> oracle;
  Function *caller = nullptr;
  Function *callee = nullptr;
  uint32_t privateRegion = 0;
  uint32_t summaryRegion = 0;
  uint32_t pointerRegion = 0;
  uint32_t calleeRegion = 0;
  uint32_t sharedRegion = 0;
  Transition transition;

  static Instruction *instruction(Function *function, StringRef name) {
    for (auto &block : *function)
      for (auto &value : block)
        if (value.getName() == name)
          return &value;
    return nullptr;
  }

  void SetUp() override {
    module = parseModuleChecked(context, R"IR(
      target datalayout = "e-p:64:64-i64:64"
      @shared = global [64 x i8] zeroinitializer
      define i32 @callee() {
        %local = alloca [64 x i8]
        ret i32 7
      }
      define void @caller() {
        %private = alloca [64 x i8]
        %summary_only = alloca [64 x i8]
        %pointers = alloca [4 x i8*]
        %result = call i32 @callee()
        ret void
      })IR",
                                "SifaMemoryCallParity");
    caller = module->getFunction("caller");
    callee = module->getFunction("callee");
    oracle = std::make_unique<HeapRegionOracle>(*module);
    auto region = [&](Function *function, StringRef name) {
      return oracle
          ->getCanonicalAllocationRegionId(*function,
                                           *instruction(function, name))
          .value_or(0);
    };
    privateRegion = region(caller, "private");
    summaryRegion = region(caller, "summary_only");
    pointerRegion = region(caller, "pointers");
    calleeRegion = region(callee, "local");
    sharedRegion =
        oracle->getGlobalRegionId(module->getGlobalVariable("shared"))
            .value_or(0);
    ASSERT_NE(privateRegion, 0u);
    ASSERT_NE(summaryRegion, 0u);
    ASSERT_NE(pointerRegion, 0u);
    ASSERT_NE(calleeRegion, 0u);
    ASSERT_NE(sharedRegion, 0u);
    ASSERT_TRUE(oracle->isStrictlyLocalTo(privateRegion, *caller));
    ASSERT_TRUE(oracle->isStrictlyLocalTo(summaryRegion, *caller));
    ASSERT_TRUE(oracle->isStrictlyLocalTo(pointerRegion, *caller));
    transition.kind = TransitionKind::ReturnSummary;
    transition.call = cast<CallBase>(instruction(caller, "result"));
    transition.callee = callee;
    // Exercise the call-based fallback when the transition omits source.
  }
};

TEST_F(SifaMemoryCallParity, WrappedRestoresConjunctivePrivateMemory) {
  WrappedIntervalDomain domain(nullptr, nullptr, oracle.get());
  auto state = domain.top();
  auto intersect = [](const Interval &a, const Interval &b) {
    return a.intersect(b);
  };
  state.regionMemory().refineCellWithFn({privateRegion, 0, 4, false},
                                        Interval::point(0), intersect);
  state.regionMemory().refineCellWithFn({privateRegion, 0, 8, false},
                                        Interval::point(0), intersect);
  state.regionMemory().setSmashedConstraint(privateRegion, {0, 8, false}, 4);
  state.regionMemory().setSmashedConstraint(privateRegion, {0, 16, false}, 8);
  state.regionMemory().setSmashedConstraint(summaryRegion, Interval::point(0),
                                            0);
  state.pointerRegionMemory().setSmashedConstraint(
      pointerRegion, PointerAbstractValue::nullPtr(), 8);
  state.pointerRegionMemory().refineCellWithFn(
      {pointerRegion, 0, 8, false}, PointerAbstractValue::nullPtr(),
      [](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        return a.narrow(b);
      });
  state.zeroInitRegions().insert(summaryRegion);
  state.zeroInitRegions().insert(pointerRegion);

  auto projected = domain.postCall(transition, state);
  EXPECT_TRUE(projected.regionMemory().empty());
  EXPECT_TRUE(projected.pointerRegionMemory().empty());
  EXPECT_TRUE(projected.zeroInitRegions().empty());

  auto summary = domain.top();
  summary.regionMemory().setSmashed(calleeRegion, Interval::point(9), 4);
  summary.pointerRegionMemory().setSmashed(calleeRegion,
                                           PointerAbstractValue::nullPtr(), 8);
  summary.zeroInitRegions().insert(calleeRegion);
  // Private facts from another invocation must not leak into the saved frame.
  summary.regionMemory().setSmashed(summaryRegion, Interval::point(99), 4);
  summary.zeroInitRegions().insert(privateRegion);
  const auto result = domain.postReturn(transition, state, summary);
  EXPECT_EQ(result.regionMemory(), state.regionMemory());
  EXPECT_EQ(result.pointerRegionMemory(), state.pointerRegionMemory());
  EXPECT_EQ(result.zeroInitRegions(), state.zeroInitRegions());
}

TEST_F(SifaMemoryCallParity, CongruenceRestoresAllPrivateWidthsAndCells) {
  CongruenceDomain domain(nullptr, nullptr, oracle.get());
  auto state = domain.top();
  auto intersect = [](const Congruence &a, const Congruence &b) {
    return a.meet(b);
  };
  state.regionMemory().refineCellWithFn({privateRegion, 0, 4, false},
                                        Congruence::constant(0), intersect);
  state.regionMemory().refineCellWithFn({privateRegion, 0, 8, false},
                                        Congruence::constant(0), intersect);
  state.regionMemory().setSmashedConstraint(privateRegion,
                                            Congruence::create(2, 0), 4);
  state.regionMemory().setSmashedConstraint(privateRegion,
                                            Congruence::create(4, 0), 8);
  state.regionMemory().setSmashedConstraint(summaryRegion,
                                            Congruence::constant(0), 4);
  const auto projected = domain.postCall(transition, state);
  EXPECT_TRUE(projected.regionMemory().empty());
  auto summary = domain.top();
  summary.regionMemory().setSmashed(calleeRegion, Congruence::constant(9), 4);
  summary.regionMemory().setSmashed(summaryRegion, Congruence::constant(99), 8);
  const auto result = domain.postReturn(transition, state, summary);
  EXPECT_EQ(result.regionMemory(), state.regionMemory());
}

TEST_F(SifaMemoryCallParity, EqualityProjectsOverlappingAccessibleConstraints) {
  EqDomain domain(nullptr, nullptr, oracle.get());
  const auto *small = ConstantInt::get(Type::getInt32Ty(context), 0);
  const auto *wide = ConstantInt::get(Type::getInt64Ty(context), 0);
  EqState narrow, broad;
  narrow.setRegionMemory({sharedRegion, 0, 4, false}, small);
  broad.setRegionMemory({sharedRegion, 0, 8, false}, wide);
  const auto state = domain.meet(narrow, broad);
  ASSERT_EQ(state.regionMemory().size(), 2u);
  const auto projected = domain.postCall(transition, state);
  EXPECT_EQ(projected.regionMemory().size(), 2u);
  EXPECT_EQ(projected.getRegionMemory({sharedRegion, 0, 4, false}), small);
  EXPECT_EQ(projected.getRegionMemory({sharedRegion, 0, 8, false}), wide);
  const auto returned = domain.postReturn(transition, domain.top(), projected);
  EXPECT_EQ(returned.regionMemory().size(), 2u);
  EXPECT_EQ(returned.getRegionMemory({sharedRegion, 0, 4, false}), small);
  EXPECT_EQ(returned.getRegionMemory({sharedRegion, 0, 8, false}), wide);
}

TEST_F(SifaMemoryCallParity, EqualityRestoresOverlappingPrivateConstraints) {
  EqDomain domain(nullptr, nullptr, oracle.get());
  const auto *small = ConstantInt::get(Type::getInt32Ty(context), 0);
  const auto *wide = ConstantInt::get(Type::getInt64Ty(context), 0);
  EqState narrow, broad;
  narrow.setRegionMemory({privateRegion, 0, 4, false}, small);
  broad.setRegionMemory({privateRegion, 0, 8, false}, wide);
  const auto state = domain.meet(narrow, broad);
  ASSERT_EQ(state.regionMemory().size(), 2u);
  EXPECT_TRUE(domain.postCall(transition, state).regionMemory().empty());
  auto summary = domain.top();
  summary.setRegionMemory({calleeRegion, 0, 4, false}, small);
  const auto result = domain.postReturn(transition, state, summary);
  EXPECT_EQ(result.regionMemory().size(), 2u);
  EXPECT_EQ(result.getRegionMemory({privateRegion, 0, 4, false}), small);
  EXPECT_EQ(result.getRegionMemory({privateRegion, 0, 8, false}), wide);
}

TEST_F(SifaMemoryCallParity, EqualityReturnReplacesPreviousCallResult) {
  EqDomain domain(nullptr, nullptr, oracle.get());
  auto state = domain.top();
  const auto *old = ConstantInt::get(Type::getInt32Ty(context), 1);
  state.unite(transition.call, old);
  state.setRegionMemory({privateRegion, 0, 4, false}, transition.call);
  const auto result = domain.postReturn(transition, state, domain.top());
  ASSERT_FALSE(result.isBottom());
  EXPECT_EQ(EqDomain::queryConstant(result, transition.call),
            std::optional<int64_t>(7));
  // The old return value stored in caller-private memory remains 1.
  const auto *memory = result.getRegionMemory({privateRegion, 0, 4, false});
  ASSERT_NE(memory, nullptr);
  EXPECT_EQ(EqDomain::queryConstant(result, memory), std::optional<int64_t>(1));
}

TEST(SifaMemoryCallReturns, CongruenceReplacesPointerAlignment) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define i8* @callee(i1 %choice, i8* %a, i8* %b) {
      br i1 %choice, label %left, label %right
    left:
      ret i8* %a
    right:
      ret i8* %b
    }
    define void @caller(i1 %choice, i8* %a, i8* %b) {
      %result = call i8* @callee(i1 %choice, i8* %a, i8* %b)
      ret void
    })IR",
                                   "CongruencePointerReturn");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("callee");
  Transition transition;
  transition.kind = TransitionKind::ReturnSummary;
  transition.call = cast<CallBase>(&caller->getEntryBlock().front());
  transition.callee = callee;
  CongruenceDomain domain;
  auto state = domain.top();
  state.setPtrAlignment(transition.call, Congruence::create(16, 0));
  auto summary = domain.top();
  EXPECT_TRUE(domain.postReturn(transition, state, summary)
                  .getPtrAlignment(transition.call)
                  .isTop());
  summary.setPtrAlignment(callee->getArg(1), Congruence::create(4, 0));
  summary.setPtrAlignment(callee->getArg(2), Congruence::create(8, 0));
  const auto result = domain.postReturn(transition, state, summary);
  EXPECT_EQ(result.getPtrAlignment(transition.call), Congruence::create(4, 0));
  EXPECT_TRUE(result.get(transition.call).isTop());
}

class SifaWrappedMemsetParity : public testing::Test {
protected:
  void check(StringRef destination, StringRef length, bool wholeObject,
             bool noOp = false, bool twoTargets = false) {
    LLVMContext context;
    const std::string ir = R"IR(
      target datalayout = "e-p:64:64-i64:64"
      declare void @llvm.memset.p0i8.i64(i8* nocapture writeonly, i8, i64, i1)
      @a = internal global [16 x i8] zeroinitializer
      @b = internal global [16 x i8] zeroinitializer
      define void @f(i1 %choice, i64 %length) {
        %rawa = bitcast [16 x i8]* @a to i8*
        %rawb = bitcast [16 x i8]* @b to i8*
        %offset = getelementptr i8, i8* %rawa, i64 4
        %selected = select i1 %choice, i8* %rawa, i8* %rawb
        call void @llvm.memset.p0i8.i64(i8* )IR" +
                           destination.str() + ", i8 0, i64 " + length.str() +
                           R"IR(, i1 false)
        ret void
      })IR";
    auto module = parseModuleChecked(context, ir, "WrappedMemsetCoverage");
    auto *function = module->getFunction("f");
    auto &block = function->getEntryBlock();
    auto *memset = dyn_cast<MemSetInst>(block.getTerminator()->getPrevNode());
    ASSERT_NE(memset, nullptr);
    auto aa = symabs_ai::createVerificationAliasAnalysis(*module, "sparrow");
    HeapRegionOracle oracle(*module, aa.get());
    const auto first = oracle.getGlobalRegionId(module->getNamedGlobal("a"));
    const auto second = oracle.getGlobalRegionId(module->getNamedGlobal("b"));
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    const auto access =
        oracle.resolveAccess(*function, memset, memset->getRawDest(), 0);
    ASSERT_EQ(access.kind, AccessResolutionKind::ExactTargets);
    ASSERT_EQ(access.targets.size(), twoTargets ? 2u : 1u);
    WrappedIntervalDomain domain(nullptr, nullptr, &oracle);
    Transition prefix;
    prefix.kind = TransitionKind::Edge;
    prefix.source = &block;
    prefix.stopBefore = memset;
    auto state = domain.post(prefix, domain.top());
    const int64_t untouchedOffset = destination == "%offset" ? 0 : 8;
    state.regionMemory().strongUpdate({*first, untouchedOffset, 4, false},
                                      Interval::point(37));
    state.regionMemory().strongUpdate({*second, 8, 4, false},
                                      Interval::point(42));
    state.pointerRegionMemory().strongUpdate(
        {*first, 8, 8, false}, PointerAbstractValue::singleton(*second));
    Transition transition;
    transition.kind = TransitionKind::Edge;
    transition.source = &block;
    transition.segmentStart = memset;
    transition.stopBefore = block.getTerminator();
    const auto result = domain.post(transition, state);
    ASSERT_FALSE(result.isBottom());
    if (noOp) {
      EXPECT_EQ(result, state);
      WrappedIntervalDomain withoutOracle;
      EXPECT_EQ(withoutOracle.post(transition, state), state);
      return;
    }
    if (wholeObject) {
      EXPECT_TRUE(result.zeroInitRegions().count(*first));
      EXPECT_EQ(result.regionMemory().lookup({*first, 8, 4, false}),
                Interval::point(0));
      EXPECT_EQ(result.regionMemory().lookupSmashed(*first, 0),
                Interval::point(0));
      EXPECT_TRUE(result.pointerRegionMemory()
                      .lookup({*first, 8, 8, false})
                      .isDefinitelyNull());
    } else {
      EXPECT_FALSE(result.zeroInitRegions().count(*first));
      EXPECT_TRUE(result.regionMemory().lookupSmashed(*first, 0).isTop());
      const auto untouched =
          result.regionMemory().lookup({*first, untouchedOffset, 4, false});
      EXPECT_TRUE(IntervalRegionOps::leq(Interval::point(37), untouched));
      EXPECT_TRUE(
          result.pointerRegionMemory().lookup({*first, 8, 8, false}).isTop());
    }
    EXPECT_FALSE(result.zeroInitRegions().count(*second));
    EXPECT_TRUE(IntervalRegionOps::leq(
        Interval::point(42),
        result.regionMemory().lookup({*second, 8, 4, false})));
  }
};

TEST_F(SifaWrappedMemsetParity, PartialZeroDoesNotInitializeWholeObject) {
  check("%rawa", "4", false);
}
TEST_F(SifaWrappedMemsetParity, ZeroLengthPreservesMemory) {
  check("%rawa", "0", false, true);
}
TEST_F(SifaWrappedMemsetParity, NonzeroOffsetDoesNotInitializeWholeObject) {
  check("%offset", "12", false);
}
TEST_F(SifaWrappedMemsetParity, UnknownLengthDoesNotInitializeWholeObject) {
  check("%rawa", "%length", false);
}
TEST_F(SifaWrappedMemsetParity, MayTargetsDoNotBothBecomeZero) {
  check("%selected", "16", false, false, true);
}
TEST_F(SifaWrappedMemsetParity, FullZeroInitializesExactlyOneObject) {
  check("%rawa", "16", true);
}
} // namespace
