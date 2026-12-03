#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "llvm/IR/Instructions.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {
Instruction *instruction(Function *function, StringRef name) {
  for (auto &block : *function)
    for (auto &value : block)
      if (value.getName() == name)
        return &value;
  return nullptr;
}

Transition callTransition(Function *caller, Function *callee,
                          StringRef name = "result") {
  Transition edge;
  edge.call = cast<CallBase>(instruction(caller, name));
  edge.source = const_cast<BasicBlock *>(edge.call->getParent());
  edge.callee = callee;
  edge.kind = TransitionKind::ReturnSummary;
  return edge;
}

GaugeValue affine(uintptr_t counter, int64_t coefficient, int64_t constant) {
  auto value = GaugeValue::point(constant);
  value.lb.coeffs[counter] = coefficient;
  value.ub.coeffs[counter] = coefficient;
  return value;
}

GaugeState exitState(const GaugeDomain &domain, BasicBlock &block,
                     const GaugeState &state) {
  Transition edge;
  edge.source = &block;
  return domain.post(edge, state);
}

TEST(PlasmaGaugeCallParity, PointerArgumentsAndRepeatedResultsReplaceOldFacts) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define i8* @identity(i8* %p) { ret i8* %p }
    define i8* @caller(i8* %p) {
      %result = call i8* @identity(i8* %p)
      ret i8* %result
    })IR", "GaugePointerCalls");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("identity");
  auto call = callTransition(caller, callee);
  GaugeDomain domain;
  auto state = domain.top();
  const auto pointer = PointerAbstractValue::singleton(
      123, Interval::point(4), Interval::point(32));
  state.setPointer(caller->getArg(0), pointer);
  auto entry = domain.postCall(call, state);
  EXPECT_EQ(domain.queryPointer(entry, callee->getArg(0)), pointer);
  EXPECT_FALSE(entry.getPointer(caller->getArg(0)).has_value());
  auto summary = exitState(domain, callee->getEntryBlock(), entry);
  state = domain.postReturn(call, state, summary);
  EXPECT_EQ(domain.queryPointer(state, call.call), pointer);

  // Another visit to this same call returns null instead of the old object.
  entry.setPointer(callee->getArg(0), PointerAbstractValue::nullPtr());
  entry.set(callee->getArg(0), GaugeValue::point(0));
  summary = exitState(domain, callee->getEntryBlock(), entry);
  state = domain.postReturn(call, state, summary);
  EXPECT_TRUE(domain.queryPointer(state, call.call).isDefinitelyNull());
  EXPECT_EQ(domain.queryInterval(state, call.call), Interval::point(0));

  // A subsequently unknown result must also remove the numeric null fact.
  summary = exitState(domain, callee->getEntryBlock(), domain.top());
  state = domain.postReturn(call, state, summary);
  EXPECT_TRUE(domain.queryPointer(state, call.call).isTop());
  EXPECT_TRUE(domain.queryInterval(state, call.call).isTop());
}

TEST(PlasmaGaugeCallParity, NullActualAndArgumentAttributesReachFormals) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @target() { ret void }
    define void @callee(i8* %p, i8* %q, void ()* %fn) { ret void }
    define void @caller(i8* nonnull dereferenceable(16) %p) {
      call void @callee(i8* null, i8* %p, void ()* @target)
      ret void
    })IR", "GaugePointerAttributes");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("callee");
  Transition call;
  call.source = &caller->getEntryBlock();
  call.call = cast<CallBase>(&caller->getEntryBlock().front());
  call.callee = callee;
  GaugeDomain domain;
  auto state = domain.top();
  state.set(callee->getArg(0), GaugeValue::point(99));
  state.setPointer(callee->getArg(1), PointerAbstractValue::nullPtr());
  auto entry = domain.postCall(call, state);
  EXPECT_TRUE(domain.queryPointer(entry, callee->getArg(0)).isDefinitelyNull());
  EXPECT_EQ(domain.queryInterval(entry, callee->getArg(0)), Interval::point(0));
  const auto object = domain.queryPointer(entry, callee->getArg(1));
  EXPECT_TRUE(object.isDefinitelyNonNull());
  EXPECT_EQ(object.allocBytes, (Interval{16, std::nullopt, false}));
  EXPECT_TRUE(domain.queryPointer(entry, callee->getArg(2)).isDefinitelyNonNull());
}

TEST(PlasmaGaugeCallParity, GlobalPointerReturnsUseTheSharedOracle) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    @object = global [16 x i8] zeroinitializer
    define i8* @callee() {
      ret i8* getelementptr ([16 x i8], [16 x i8]* @object, i64 0, i64 3)
    }
    define i8* @caller() {
      %result = call i8* @callee()
      ret i8* %result
    })IR", "GaugeGlobalReturn");
  HeapRegionOracle oracle(*module);
  GaugeDomain domain(nullptr, nullptr, &oracle);
  auto *callee = module->getFunction("callee");
  auto call = callTransition(module->getFunction("caller"), callee);
  auto summary = exitState(domain, callee->getEntryBlock(), domain.top());
  auto result = domain.postReturn(call, domain.top(), summary);
  auto pointer = domain.queryPointer(result, call.call, &oracle);
  EXPECT_EQ(pointer.singleKnownRegionId(),
            oracle.getGlobalRegionId(module->getGlobalVariable("object")));
  EXPECT_EQ(pointer.offset, Interval::point(3));
  EXPECT_EQ(pointer.allocBytes, Interval::point(16));
}

TEST(PlasmaGaugeCallParity, FrameProjectionRestoresPrivateMemoryAndDropsLocals) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    @shared = global [4 x i64] zeroinitializer
    define i32 @callee() {
      %local = alloca [4 x i64]
      ret i32 0
    }
    define i32 @caller() {
      %private = alloca [4 x i64]
      %pointers = alloca [2 x i8*]
      %result = call i32 @callee()
      ret i32 %result
    })IR", "GaugeMemoryFrames");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("callee");
  HeapRegionOracle oracle(*module);
  GaugeDomain domain(nullptr, nullptr, &oracle);
  auto privateId = oracle.getCanonicalAllocationRegionId(
      *caller, *instruction(caller, "private"));
  auto pointersId = oracle.getCanonicalAllocationRegionId(
      *caller, *instruction(caller, "pointers"));
  auto localId = oracle.getCanonicalAllocationRegionId(
      *callee, *instruction(callee, "local"));
  auto sharedId = oracle.getGlobalRegionId(module->getGlobalVariable("shared"));
  ASSERT_TRUE(privateId && pointersId && localId && sharedId);
  ASSERT_TRUE(oracle.isStrictlyLocalTo(*privateId, *caller));
  ASSERT_TRUE(oracle.isStrictlyLocalTo(*pointersId, *caller));
  const RegionKey privateCell{*privateId, 0, 8, false};
  const RegionKey pointerCell{*pointersId, 0, 8, false};
  const RegionKey localCell{*localId, 0, 8, false};
  const RegionKey sharedCell{*sharedId, 0, 8, false};
  auto state = domain.top();
  state.regionMemory().setSmashed(*privateId, GaugeValue(Interval{0, 9, false}), 8);
  state.regionMemory().strongUpdate(privateCell, GaugeValue::point(0));
  auto anyPointer = PointerAbstractValue::singleton(*sharedId);
  anyPointer.mayBeNull = true;
  state.pointerRegionMemory().setSmashed(*pointersId, anyPointer, 8);
  state.pointerRegionMemory().strongUpdate(pointerCell,
                                           PointerAbstractValue::nullPtr());
  state.regionMemory().strongUpdate(sharedCell, GaugeValue::point(0));
  state.regionMemory().strongUpdate(localCell, GaugeValue::point(0));
  state.zeroInitRegions() = {*privateId, *pointersId, *localId, *sharedId};
  auto call = callTransition(caller, callee);
  auto entry = domain.postCall(call, state);
  EXPECT_TRUE(entry.regionMemory().lookup(privateCell).isTop());
  EXPECT_TRUE(entry.pointerRegionMemory().lookup(pointerCell).isTop());
  EXPECT_TRUE(entry.regionMemory().lookup(localCell).isTop());
  EXPECT_EQ(entry.regionMemory().lookup(sharedCell), GaugeValue::point(0));
  EXPECT_EQ(entry.zeroInitRegions(), std::set<uint32_t>{*sharedId});

  auto summary = domain.top();
  summary.regionMemory().strongUpdate(sharedCell, GaugeValue::point(42));
  summary.regionMemory().strongUpdate(localCell, GaugeValue::point(0));
  summary.pointerRegionMemory().setSmashed(*localId,
                                          PointerAbstractValue::nullPtr());
  summary.zeroInitRegions().insert(*localId);
  auto result = domain.postReturn(call, state, summary);
  EXPECT_EQ(result.regionMemory().lookup(privateCell), GaugeValue::point(0));
  EXPECT_EQ(result.regionMemory().lookupSmashed(*privateId, 8),
            state.regionMemory().lookupSmashed(*privateId, 8));
  EXPECT_EQ(result.pointerRegionMemory().lookup(pointerCell),
            PointerAbstractValue::nullPtr());
  EXPECT_EQ(result.pointerRegionMemory().lookupSmashed(*pointersId, 8),
            state.pointerRegionMemory().lookupSmashed(*pointersId, 8));
  EXPECT_EQ(result.regionMemory().lookup(sharedCell), GaugeValue::point(42));
  EXPECT_TRUE(result.regionMemory().lookup(localCell).isTop());
  EXPECT_TRUE(result.pointerRegionMemory().lookupSmashed(*localId).isTop());
  EXPECT_EQ(result.zeroInitRegions(),
            (std::set<uint32_t>{*privateId, *pointersId}));
}

TEST(PlasmaGaugeCallParity, AffineReturnsKeepCalleeCountersIndependentOfCaller) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define i32 @callee(i32 %x) { ret i32 %x }
    define i32 @caller(i32 %x) {
      %result = call i32 @callee(i32 %x)
      ret i32 %result
    })IR", "GaugeCounterFrames");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("callee");
  auto call = callTransition(caller, callee);
  GaugeDomain domain;
  auto state = domain.top();
  state.setCounterBound(17, {1, 3, false});
  state.set(caller->getArg(0), affine(17, 1, 0));
  auto summary = domain.top();
  summary.setCounterBound(17, {10, 12, false});
  summary.set(callee->getArg(0), affine(17, 2, 7));
  auto result = domain.postReturn(call, state, summary);
  EXPECT_EQ(domain.queryInterval(result, caller->getArg(0)),
            (Interval{1, 3, false}));
  EXPECT_TRUE(result.get(caller->getArg(0)).lb.coeffs.empty());
  EXPECT_EQ(result.get(call.call), affine(17, 2, 7));
  EXPECT_EQ(domain.queryInterval(result, call.call), (Interval{27, 31, false}));
}

TEST(PlasmaGaugeCallParity, ImplicitSummaryCountersDoNotInheritCallerBounds) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define i32 @callee(i32 %x) { ret i32 %x }
    define i32 @caller(i32 %x) {
      %result = call i32 @callee(i32 %x)
      ret i32 %result
    })IR", "GaugeImplicitCounters");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("callee");
  auto call = callTransition(caller, callee);
  GaugeDomain domain;
  auto state = domain.top();
  state.setCounterBound(23, Interval::point(2));
  state.set(caller->getArg(0), affine(23, 1, 0));
  auto summary = domain.top();
  summary.set(callee->getArg(0), affine(23, 1, 0));
  auto result = domain.postReturn(call, state, summary);
  EXPECT_EQ(domain.queryInterval(result, caller->getArg(0)), Interval::point(2));
  EXPECT_EQ(domain.queryInterval(result, call.call),
            (Interval{0, std::nullopt, false}));

  // A counter that appears only in memory still belongs to the callee frame.
  const RegionKey memory{456, 0, 4, false};
  summary.set(callee->getArg(0), GaugeValue::point(0));
  summary.regionMemory().strongUpdate(memory, affine(23, 1, 0));
  result = domain.postReturn(call, state, summary);
  EXPECT_EQ(domain.queryInterval(result, caller->getArg(0)), Interval::point(2));
  EXPECT_EQ(result.regionMemory().lookup(memory).toInterval(result.counterBounds()),
            (Interval{0, std::nullopt, false}));
}

TEST(PlasmaGaugeCallParity, CallerPrivateGaugesKeepTheirOriginalInterpretation) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define i32 @callee(i32 %x) { ret i32 %x }
    define i32 @caller(i32 %x) {
      %private = alloca i32
      %result = call i32 @callee(i32 %x)
      ret i32 %result
    })IR", "GaugePrivateCounterFrames");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("callee");
  HeapRegionOracle oracle(*module);
  GaugeDomain domain(nullptr, nullptr, &oracle);
  auto region = oracle.getCanonicalAllocationRegionId(
      *caller, *instruction(caller, "private"));
  ASSERT_TRUE(region.has_value());
  const RegionKey cell{*region, 0, 4, false};
  auto state = domain.top();
  state.setCounterBound(31, {1, 3, false});
  state.regionMemory().strongUpdate(cell, affine(31, 2, 1));
  auto summary = domain.top();
  summary.setCounterBound(31, {20, 30, false});
  summary.set(callee->getArg(0), affine(31, 1, 0));
  auto result = domain.postReturn(callTransition(caller, callee), state, summary);
  EXPECT_EQ(result.regionMemory().lookup(cell).toInterval(result.counterBounds()),
            (Interval{3, 7, false}));
  EXPECT_TRUE(result.regionMemory().lookup(cell).lb.coeffs.empty());
}

TEST(PlasmaGaugeCallParity, JoinedReturnSlotsPreserveDifferentAffineOperands) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define i32 @callee(i1 %choice, i32 %x) {
      br i1 %choice, label %left, label %right
    left:
      %a = add nsw i32 %x, 1
      ret i32 %a
    right:
      %b = add nsw i32 %x, 2
      ret i32 %b
    }
    define i32 @caller(i1 %choice, i32 %x) {
      %result = call i32 @callee(i1 %choice, i32 %x)
      ret i32 %result
    })IR", "GaugeReturnSlots");
  auto *callee = module->getFunction("callee");
  GaugeDomain domain;
  auto entry = domain.top();
  entry.setCounterBound(37, {0, 8, false});
  entry.set(callee->getArg(1), affine(37, 2, 0));
  auto left = exitState(domain, *instruction(callee, "a")->getParent(), entry);
  auto right = exitState(domain, *instruction(callee, "b")->getParent(), entry);
  auto summary = domain.join(left, right);
  auto call = callTransition(module->getFunction("caller"), callee);
  auto result = domain.postReturn(call, domain.top(), summary);
  const auto returned = result.get(call.call);
  EXPECT_EQ(returned.lb.coeffs, (std::map<uintptr_t, int64_t>{{37, 2}}));
  EXPECT_EQ(returned.ub.coeffs, (std::map<uintptr_t, int64_t>{{37, 2}}));
  EXPECT_EQ(returned.lb.constant, 1);
  EXPECT_EQ(returned.ub.constant, 2);
}

TEST(PlasmaGaugeCallParity, RefineStandaloneGaugeUpdatesCountersWithoutFakeValues) {
  GaugeDomain domain;
  auto state = domain.top();
  state.setCounterBound(41, {0, 20, false});
  const auto original = affine(41, 2, 3);
  auto value = GaugeDomain::refineValue(state, original, {9, 15, false});
  EXPECT_FALSE(state.isBottom());
  EXPECT_EQ(state.getCounterBound(41), (Interval{3, 6, false}));
  EXPECT_EQ(value, original);
  EXPECT_TRUE(state.values().empty());
  EXPECT_EQ(value.toInterval(state.counterBounds()), (Interval{9, 15, false}));

  value = GaugeDomain::refineValue(state, value, {std::nullopt, 8, false});
  EXPECT_TRUE(value.isBottom());
  EXPECT_TRUE(state.isBottom());
}

TEST(PlasmaGaugeCallParity, RefineStandaloneGaugeTightensConstantSides) {
  GaugeDomain domain;
  auto state = domain.top();
  auto value = affine(43, 2, 0);
  value.ub = GaugeBound::posInf();
  value = GaugeDomain::refineValue(state, value, {0, 11, false});
  EXPECT_EQ(value.lb.coeffs, (std::map<uintptr_t, int64_t>{{43, 2}}));
  EXPECT_TRUE(value.ub.isConstant());
  EXPECT_EQ(value.ub.constant, 11);
  EXPECT_EQ(state.getCounterBound(43), (Interval{0, 5, false}));
  EXPECT_TRUE(state.values().empty());
  auto constant = GaugeDomain::refineValue(
      state, GaugeValue(Interval{-10, 10, false}), {1, 5, false});
  EXPECT_EQ(constant, GaugeValue(Interval{1, 5, false}));
}
} // namespace
