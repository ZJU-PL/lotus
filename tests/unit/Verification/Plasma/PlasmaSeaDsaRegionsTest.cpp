#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/SeaDsaRegions.h"
#include "gtest/gtest.h"

namespace {
using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;
using Kind = SeaDsaRegions::Kind;
using Effect = SeaDsaRegions::Effect;

TEST(PlasmaSeaDsaRegions, TypedFieldsShareAnObjectButKeepTheirByteRanges) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    target datalayout = "e-p:64:64-i64:64"
    %record = type { i1, i32, i32* }
    @counter = internal global i32 0
    define i32 @main() {
      %obj = alloca %record
      %flag = getelementptr %record, %record* %obj, i64 0, i32 0
      %num = getelementptr %record, %record* %obj, i64 0, i32 1
      %addr = getelementptr %record, %record* %obj, i64 0, i32 2
      %target = alloca i32
      store i1 true, i1* %flag
      store i32 42, i32* %num
      store i32* %target, i32** %addr
      %v = load i32, i32* @counter
      ret i32 %v
    }
  )",
                                   "TypedFields");
  auto *main = module->getFunction("main");
  for (const char *variant : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(variant);
    auto aa = symabs_ai::createVerificationAliasAnalysis(*module, variant);
    ASSERT_TRUE(aa);
    HeapRegionOracle oracle(*module, aa.get());
    SeaDsaRegions regions(oracle);
    auto field = [&](StringRef name) {
      return regions.field(*main, *findInst(main, name));
    };
    auto *flag = field("flag");
    auto *num = field("num");
    auto *addr = field("addr");
    ASSERT_TRUE(flag && num && addr);
    EXPECT_EQ(flag->kind, Kind::Bool);
    EXPECT_EQ(flag->bitWidth, 1u);
    EXPECT_EQ(flag->key.size, 1u);
    EXPECT_EQ(num->kind, Kind::Integer);
    EXPECT_EQ(num->bitWidth, 32u);
    EXPECT_EQ(addr->kind, Kind::Pointer);
    EXPECT_EQ(addr->bitWidth, 64u);
    EXPECT_EQ(flag->key.offset, 0);
    EXPECT_EQ(num->key.offset, 4);
    EXPECT_EQ(addr->key.offset, 8);
    EXPECT_EQ(flag->objectId, num->objectId);
    EXPECT_EQ(num->objectId, addr->objectId);
    EXPECT_FALSE(flag->key.overlaps(num->key));
    EXPECT_FALSE(num->key.overlaps(addr->key));
    auto *counter = module->getNamedGlobal("counter");
    auto *global = regions.field(*main, *counter);
    ASSERT_TRUE(global);
    EXPECT_EQ(global->singleton, counter);
    auto access = oracle.resolveAccess(*main, nullptr, counter, 4);
    ASSERT_TRUE(access.canStrongUpdate());
    EXPECT_EQ(regions.field(access.targets.front()), global);
    const auto *iface = regions.function(*main);
    ASSERT_TRUE(iface);
    EXPECT_TRUE(llvm::any_of(iface->equivalenceClasses, [&](const auto &group) {
      return group.size() == 3 && group.front().objectId == flag->objectId;
    }));
  }
}

TEST(PlasmaSeaDsaRegions, OverlapsSequencesAndRecursiveObjects) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    %link = type { %link* }
    define i32 @main(i64 %index) {
      %base = alloca i32
      %bytes = bitcast i32* %base to i8*
      %second = getelementptr i8, i8* %bytes, i64 1
      store i32 17, i32* %base
      store i8 0, i8* %second
      %arr = alloca i32, i64 32
      %elem = getelementptr i32, i32* %arr, i64 %index
      store i32 7, i32* %elem
      %node = alloca %link
      %next = getelementptr %link, %link* %node, i32 0, i32 0
      store %link* %node, %link** %next
      ret i32 0
    }
  )",
                                   "Shape");
  auto *main = module->getFunction("main");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*module, "seadsa-ci");
  ASSERT_TRUE(aa);
  HeapRegionOracle oracle(*module, aa.get());
  SeaDsaRegions regions(oracle);
  for (const char *name : {"base", "second"}) {
    auto *field = regions.field(*main, *findInst(main, name));
    ASSERT_TRUE(field);
    EXPECT_FALSE(field->typed());
    EXPECT_FALSE(field->key.isSingletonScalar());
  }
  auto *elem = regions.field(*main, *findInst(main, "elem"));
  ASSERT_TRUE(elem);
  EXPECT_TRUE(elem->isSequence);
  EXPECT_TRUE(elem->key.isWholeObject());
  EXPECT_EQ(elem->kind, Kind::Integer);
  auto *node = regions.field(*main, *findInst(main, "node"));
  ASSERT_TRUE(node);
  EXPECT_TRUE(node->isCyclic);
  EXPECT_FALSE(elem->isCyclic);
}

TEST(PlasmaSeaDsaRegions, ParameterReadMutationAndReturnOnlyOutputs) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    declare noalias i8* @malloc(i64)
    define internal i32* @copy(i32* %src, i32* %dst) {
      %a = load i32, i32* %src
      store i32 %a, i32* %dst
      %raw = call i8* @malloc(i64 4)
      %fresh = bitcast i8* %raw to i32*
      store i32 %a, i32* %fresh
      ret i32* %fresh
    }
    define i32 @main() {
      %src = alloca i32
      %dst = alloca i32
      %output = call i32* @copy(i32* %src, i32* %dst)
      %v = load i32, i32* %output
      ret i32 %v
    }
  )",
                                   "CallRegions");
  auto *main = module->getFunction("main");
  auto *copy = module->getFunction("copy");
  auto *call = cast<CallBase>(findInst(main, "output"));
  for (const char *variant : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(variant);
    auto aa = symabs_ai::createVerificationAliasAnalysis(*module, variant);
    ASSERT_TRUE(aa);
    HeapRegionOracle oracle(*module, aa.get());
    SeaDsaRegions regions(oracle);
    const auto *edge = regions.call(*call);
    ASSERT_TRUE(edge);
    EXPECT_TRUE(edge->complete);
    EXPECT_EQ(edge->callee, copy);
    const auto *iface = regions.function(*copy);
    ASSERT_TRUE(iface);
    EXPECT_FALSE(iface->readOnly.empty());
    EXPECT_FALSE(iface->modified.empty());
    EXPECT_FALSE(iface->fresh.empty());
    for (const auto &expect : {std::make_pair("src", Effect::ReadOnly),
                               std::make_pair("dst", Effect::Modified),
                               std::make_pair("output", Effect::New)}) {
      auto *actual = regions.field(*main, *findInst(main, expect.first));
      ASSERT_TRUE(actual);
      EXPECT_TRUE(llvm::any_of(edge->bindings, [&](const auto &b) {
        return b.compatible && b.effect == expect.second &&
               b.actual.objectId == actual->objectId &&
               b.formal.kind == Kind::Integer;
      })) << expect.first;
    }
  }
  HeapRegionOracle noAA(*module);
  SeaDsaRegions empty(noAA);
  EXPECT_FALSE(empty.function(*copy));
  EXPECT_FALSE(empty.call(*call));
}

TEST(PlasmaSeaDsaRegions, MismatchedWidthDisablesSlotAtEveryCallSite) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    define internal i32 @read(i32* %p) {
      %v = load i32, i32* %p
      ret i32 %v
    }
    define i32 @main() {
      %a = alloca i32
      %b = alloca i32
      %ok = call i32 @read(i32* %a)
      %bad = call i32 @read(i32* %b)
      %sum = add i32 %ok, %bad
      ret i32 %sum
    }
  )",
                                   "MixedWidths");
  auto *main = module->getFunction("main");
  auto *read = module->getFunction("read");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*module, "seadsa");
  ASSERT_TRUE(aa);
  auto *dsa = aa->getSeaDsaGlobalAnalysis();
  ASSERT_TRUE(dsa && dsa->hasGraph(*main) && dsa->hasGraph(*read));
  auto &g = dsa->getGraph(*main);
  ASSERT_NE(&g, &dsa->getGraph(*read));
  // SeaDSA normally unifies access types in its final propagation step.
  // Simulate a partial graph with a type disagreement at just one caller.
  auto *b = findInst(main, "b");
  ASSERT_TRUE(g.hasCell(*b));
  auto *n = g.getCell(*b).getNode();
  ASSERT_TRUE(n);
  n->types().clear();
  n->addAccessedType(0, Type::getInt16Ty(ctx));
  HeapRegionOracle oracle(*module, aa.get());
  SeaDsaRegions regions(oracle);
  for (StringRef name : {"ok", "bad"}) {
    auto *edge = regions.call(*cast<CallBase>(findInst(main, name)));
    ASSERT_TRUE(edge && edge->complete);
    ASSERT_EQ(edge->bindings.size(), 1u);
    const auto &slot = edge->bindings.front();
    EXPECT_EQ(slot.formal.bitWidth, 32u);
    EXPECT_EQ(slot.actual.bitWidth, name == "ok" ? 32u : 16u);
    EXPECT_FALSE(slot.compatible);
  }
  auto *iface = regions.function(*read);
  ASSERT_TRUE(iface);
  EXPECT_TRUE(iface->readOnly.empty());
}

TEST(PlasmaSeaDsaRegions, SharedGlobalsAndPerCallFieldsUseOneIndexSpace) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    @global = internal global i32 1
    define internal i32 @left(i32* %p) {
      %g = load i32, i32* @global
      store i32 %g, i32* %p
      ret i32 %g
    }
    define internal i32 @right(i32* %p) {
      %g = load i32, i32* @global
      store i32 %g, i32* %p
      ret i32 %g
    }
    define i32 @main() {
      %a = alloca i32
      %b = alloca i32
      %x = call i32 @left(i32* %a)
      %y = call i32 @right(i32* %b)
      ret i32 %y
    }
  )",
                                   "SharedBindings");
  auto *main = module->getFunction("main");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*module, "seadsa-ci");
  ASSERT_TRUE(aa);
  HeapRegionOracle oracle(*module, aa.get());
  SeaDsaRegions regions(oracle);
  auto *a = regions.field(*main, *findInst(main, "a"));
  auto *b = regions.field(*main, *findInst(main, "b"));
  auto *g = regions.field(*main, *module->getNamedGlobal("global"));
  ASSERT_TRUE(a && b && g);
  auto *x = regions.call(*cast<CallBase>(findInst(main, "x")));
  auto *y = regions.call(*cast<CallBase>(findInst(main, "y")));
  ASSERT_TRUE(x && y && x->complete && y->complete);
  EXPECT_EQ(x->bindings.globals.data(), y->bindings.globals.data());
  EXPECT_FALSE(x->byActual.count(b->key.regionId));
  EXPECT_FALSE(y->byActual.count(a->key.regionId));
  for (const auto *edge : {x, y}) {
    const auto *local = edge == x ? a : b;
    for (const auto *field : {local, g}) {
      auto ids = edge->byActual.lookup(field->key.regionId);
      ASSERT_EQ(ids.size(), 1u);
      ASSERT_LT(ids.front(), edge->bindings.size());
      EXPECT_EQ(edge->bindings[ids.front()].actual.key, field->key);
    }
    EXPECT_EQ(std::distance(edge->bindings.begin(), edge->bindings.end()),
              edge->bindings.size());
  }
}
} // namespace
