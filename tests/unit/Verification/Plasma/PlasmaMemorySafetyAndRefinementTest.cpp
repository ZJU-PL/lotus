//===-- PlasmaMemorySafetyAndRefinementTest.cpp -----------------------------===//
//
// Comprehensive unit tests for Plasma Domain Modernization (Items 1, 2, and 4):
//   1. RegionMemoryMap: adaptiveSmashRegion, sound enforceCap, overlapping
//      copyRange (forward/backward memmove), safe/unsafe split memsetRange,
//      and stride-aware weakUpdateRangeWithStride.
//   2. PointerAbstractValue (20+ tracked bases, mergePointerSet,
//      unsignedOffsetRange) and MemoryValueDomain<PackedOctagonDomain>
//      (relational store/load copy, cell-relocating memcpy, targeted atomicrmw
//      invalidation, queryPointerSet fallback after range write).
//   3. UninitializedDomain byte-range splitting, coalescing, malloc/calloc,
//      memset, and memcpy slice relocation.
//   4. LifetimeDomain UAF, DoubleFree, may-free join to Top, and
//      interprocedural Use-After-Return on escaping stack allocas.
//   5. PartitioningDomain disjunctive flag correlation vs unpartitioned
//      SplitWrappedIntervalDomain.
//   6. Legacy domain COW mutation isolation, targeted atomicrmw invalidation,
//      and cell-relocating memcpy across IntervalDomain, CongruenceDomain,
//      ExplicitValueDomain, and NonZeroDomain.
//   7. PropertyChecker forward-backward warning refutation
//      (enableBackwardRefinement = false vs true, plus non-refutation of
//      genuinely unsafe division).
//   8. PropertyChecker end-to-end UseAfterFree, DoubleFree, UninitializedRead,
//      "PartitionedSplitWrapped", and "MemoryPackedOctagon".
//
//===----------------------------------------------------------------------===//

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/MemoryValueDomain.h"
#include "Verification/Plasma/Domain/Core/PartitioningDomain.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Plasma.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"

#include "gtest/gtest.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {

static const Instruction *findInstByName(const Function &F,
                                         llvm::StringRef name) {
  for (const auto &BB : F)
    for (const auto &I : BB)
      if (I.getName() == name)
        return &I;
  return nullptr;
}

static BasicBlock *findBlockByName(Function &F, llvm::StringRef name) {
  for (auto &BB : F)
    if (BB.getName() == name)
      return &BB;
  return nullptr;
}

static const Argument *findArgByName(const Function &F, llvm::StringRef name) {
  for (const auto &Arg : F.args())
    if (Arg.getName() == name)
      return &Arg;
  return nullptr;
}

static Interval mkIv(int64_t lo, int64_t hi) { return Interval{lo, hi, false}; }

// ===========================================================================
// 1. RegionMemoryMapAdaptiveSmashCopyMemsetStride
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement,
     RegionMemoryMapAdaptiveSmashCopyMemsetStride) {
  using IntervalMem = symabs_ai::RegionMemoryMap<Interval, IntervalRegionOps>;
  using symabs_ai::RegionKey;

  // --- Part A: adaptiveSmashRegion folding exact cells into smashed_ ---
  {
    IntervalMem mem;
    mem.strongUpdate(RegionKey{1, 0, 4, false}, mkIv(2, 4));
    mem.strongUpdate(RegionKey{1, 4, 4, false}, mkIv(6, 10));
    mem.strongUpdate(RegionKey{1, 8, 4, false}, mkIv(1, 3));
    mem.strongUpdate(RegionKey{2, 0, 4, false}, Interval::point(99));

    mem.adaptiveSmashRegion(/*regionId=*/1, /*width=*/4, Interval::point(0));

    // All matching 4-byte cells in region 1 are folded and erased; region 2 stays.
    EXPECT_EQ(mem.entries().size(), 1u);
    EXPECT_EQ(mem.lookupSmashed(1, 4), mkIv(0, 10));
    EXPECT_EQ(mem.lookup(RegionKey{1, 12, 4, false}), mkIv(0, 10));
    EXPECT_EQ(mem.lookup(RegionKey{2, 0, 4, false}), Interval::point(99));

    // Conflicting mismatched-width cell prevents fabricating a width-4 summary
    // and drops any stale width-4 summary while reclaiming the matching cell.
    mem.setSmashedConstraint(3, mkIv(0, 10), 4);
    mem.strongUpdate(RegionKey{3, 0, 4, false}, mkIv(1, 2));
    mem.strongUpdate(RegionKey{3, 6, 2, false}, Interval::point(5));
    mem.adaptiveSmashRegion(/*regionId=*/3, /*width=*/4, Interval::point(0));
    EXPECT_TRUE(mem.lookupSmashed(3, 4).isTop());
    EXPECT_EQ(mem.lookup(RegionKey{3, 6, 2, false}), Interval::point(5));
    EXPECT_TRUE(mem.lookup(RegionKey{3, 0, 4, false}).isTop());
  }

  // --- Part B: sound enforceCap joins evicted cells into existing smashed_
  //             without fabricating summaries for unsummarized regions ---
  {
    IntervalMem capMem;
    capMem.setSmashedConstraint(10, mkIv(0, 10), 4);
    ASSERT_TRUE(capMem.lookupSmashed(20, 4).isTop());

    for (std::size_t i = 0; i < IntervalMem::kDefaultMaxEntries; ++i) {
      capMem.strongUpdate(RegionKey{1, static_cast<int64_t>(i * 4), 4, false},
                          Interval::point(static_cast<int64_t>(i)));
    }
    EXPECT_EQ(capMem.entries().size(), IntervalMem::kDefaultMaxEntries);

    const uint64_t evictionsBefore = symabs_ai::regionMemoryEvictionCounter();

    // RegionKey{10, 0, 4, false} is the largest key and is evicted immediately;
    // because region 10 already has a width-4 summary, [20, 30] joins into it.
    capMem.strongUpdate(RegionKey{10, 0, 4, false}, mkIv(20, 30));
    EXPECT_EQ(capMem.entries().size(), IntervalMem::kDefaultMaxEntries);
    EXPECT_GT(symabs_ai::regionMemoryEvictionCounter(), evictionsBefore);
    EXPECT_EQ(capMem.lookupSmashed(10, 4), mkIv(0, 30));

    // RegionKey{20, 0, 4, false} is evicted immediately, and region 20 had NO
    // prior summary: enforceCap MUST NOT fabricate one.
    const uint64_t evictionsMid = symabs_ai::regionMemoryEvictionCounter();
    capMem.strongUpdate(RegionKey{20, 0, 4, false}, mkIv(50, 60));
    EXPECT_EQ(capMem.entries().size(), IntervalMem::kDefaultMaxEntries);
    EXPECT_GT(symabs_ai::regionMemoryEvictionCounter(), evictionsMid);
    EXPECT_TRUE(capMem.lookupSmashed(20, 4).isTop());
    EXPECT_TRUE(capMem.lookupSmashed(20, 0).isTop());
    EXPECT_TRUE(capMem.lookup(RegionKey{20, 0, 4, false}).isTop());
  }

  // --- Part C: copyRange (disjoint memcpy + overlapping forward/backward memmove) ---
  {
    IntervalMem mem;
    // Disjoint memcpy: region 1 [0, 12) -> region 2 [4, 16)
    mem.strongUpdate(RegionKey{1, 0, 4, false}, Interval::point(10));
    mem.strongUpdate(RegionKey{1, 4, 4, false}, Interval::point(20));
    mem.strongUpdate(RegionKey{1, 8, 4, false}, Interval::point(30));
    mem.strongUpdate(RegionKey{2, 0, 4, false}, Interval::point(77));
    mem.strongUpdate(RegionKey{2, 8, 4, false}, Interval::point(999));

    mem.copyRange(/*dstRegion=*/2, /*dstBaseOff=*/4, /*srcRegion=*/1,
                  /*srcBaseOff=*/0, /*numBytes=*/12, /*dstMustAlias=*/true);
    EXPECT_EQ(mem.lookup(RegionKey{2, 0, 4, false}), Interval::point(77));
    EXPECT_EQ(mem.lookup(RegionKey{2, 4, 4, false}), Interval::point(10));
    EXPECT_EQ(mem.lookup(RegionKey{2, 8, 4, false}), Interval::point(20));
    EXPECT_EQ(mem.lookup(RegionKey{2, 12, 4, false}), Interval::point(30));

    // Overlapping forward memmove (dst > src): [0, 8) -> [4, 12) in region 3.
    mem.strongUpdate(RegionKey{3, 0, 4, false}, Interval::point(1));
    mem.strongUpdate(RegionKey{3, 4, 4, false}, Interval::point(2));
    mem.strongUpdate(RegionKey{3, 8, 4, false}, Interval::point(3));

    mem.copyRange(/*dstRegion=*/3, /*dstBaseOff=*/4, /*srcRegion=*/3,
                  /*srcBaseOff=*/0, /*numBytes=*/8, /*dstMustAlias=*/true);
    EXPECT_EQ(mem.lookup(RegionKey{3, 0, 4, false}), Interval::point(1));
    EXPECT_EQ(mem.lookup(RegionKey{3, 4, 4, false}), Interval::point(1));
    EXPECT_EQ(mem.lookup(RegionKey{3, 8, 4, false}), Interval::point(2));

    // Overlapping backward memmove (dst < src): [4, 12) -> [0, 8) in region 4.
    mem.strongUpdate(RegionKey{4, 0, 4, false}, Interval::point(10));
    mem.strongUpdate(RegionKey{4, 4, 4, false}, Interval::point(20));
    mem.strongUpdate(RegionKey{4, 8, 4, false}, Interval::point(30));

    mem.copyRange(/*dstRegion=*/4, /*dstBaseOff=*/0, /*srcRegion=*/4,
                  /*srcBaseOff=*/4, /*numBytes=*/8, /*dstMustAlias=*/true);
    EXPECT_EQ(mem.lookup(RegionKey{4, 0, 4, false}), Interval::point(20));
    EXPECT_EQ(mem.lookup(RegionKey{4, 4, 4, false}), Interval::point(30));
    EXPECT_EQ(mem.lookup(RegionKey{4, 8, 4, false}), Interval::point(30));
  }

  // --- Part D: memsetRange safe/unsafe split ---
  {
    IntervalMem mem;
    mem.strongUpdate(RegionKey{5, 0, 4, false}, Interval::point(11));
    mem.strongUpdate(RegionKey{5, 4, 4, false}, Interval::point(22));
    mem.strongUpdate(RegionKey{5, 8, 4, false}, Interval::point(33));
    mem.strongUpdate(RegionKey{5, 12, 1, false}, Interval::point(5));
    mem.strongUpdate(RegionKey{5, 16, 4, false}, Interval::point(44));

    // Safe range [0, 8) is definitely zeroed; unsafe range [0, 13) may be
    // zeroed; [16, 20) is completely disjoint.
    mem.memsetRange(/*regionId=*/5, /*safeOff=*/0, /*safeLen=*/8,
                    /*unsafeOff=*/0, /*unsafeLen=*/13, Interval::point(0),
                    /*mustAlias=*/true);
    EXPECT_EQ(mem.lookup(RegionKey{5, 0, 4, false}), Interval::point(0));
    EXPECT_EQ(mem.lookup(RegionKey{5, 4, 4, false}), Interval::point(0));
    EXPECT_TRUE(mem.lookup(RegionKey{5, 8, 4, false}).isTop());
    EXPECT_EQ(mem.lookup(RegionKey{5, 12, 1, false}), mkIv(0, 5));
    EXPECT_EQ(mem.lookup(RegionKey{5, 16, 4, false}), Interval::point(44));
  }

  // --- Part E: weakUpdateRangeWithStride (aligned preserve vs misaligned erase) ---
  {
    IntervalMem mem;
    // Region 6: stride 8, writeSize 4 across [0, 16] hits offsets 0, 8, 16
    // and skips gap cells at offsets 4 and 12 untouched.
    mem.strongUpdate(RegionKey{6, 0, 4, false}, Interval::point(1));
    mem.strongUpdate(RegionKey{6, 4, 4, false}, Interval::point(2));
    mem.strongUpdate(RegionKey{6, 8, 4, false}, Interval::point(3));
    mem.strongUpdate(RegionKey{6, 12, 4, false}, Interval::point(4));
    mem.strongUpdate(RegionKey{6, 16, 4, false}, Interval::point(5));

    mem.weakUpdateRangeWithStride(/*regionId=*/6, /*minOff=*/0, /*maxOff=*/16,
                                  /*stride=*/8, /*writeSize=*/4,
                                  Interval::point(10));
    EXPECT_EQ(mem.lookup(RegionKey{6, 0, 4, false}), mkIv(1, 10));
    EXPECT_EQ(mem.lookup(RegionKey{6, 4, 4, false}), Interval::point(2));
    EXPECT_EQ(mem.lookup(RegionKey{6, 8, 4, false}), mkIv(3, 10));
    EXPECT_EQ(mem.lookup(RegionKey{6, 12, 4, false}), Interval::point(4));
    EXPECT_EQ(mem.lookup(RegionKey{6, 16, 4, false}), mkIv(5, 10));

    // Region 7: misaligned cells partially overlapping a strided write are
    // soundly erased, while out-of-range cells survive.
    mem.strongUpdate(RegionKey{7, 2, 4, false}, Interval::point(7));
    mem.strongUpdate(RegionKey{7, 10, 4, false}, Interval::point(9));
    mem.strongUpdate(RegionKey{7, 20, 4, false}, Interval::point(99));

    mem.weakUpdateRangeWithStride(/*regionId=*/7, /*minOff=*/0, /*maxOff=*/12,
                                  /*stride=*/4, /*writeSize=*/4,
                                  Interval::point(1));
    EXPECT_TRUE(mem.lookup(RegionKey{7, 2, 4, false}).isTop());
    EXPECT_TRUE(mem.lookup(RegionKey{7, 10, 4, false}).isTop());
    EXPECT_EQ(mem.lookup(RegionKey{7, 20, 4, false}), Interval::point(99));
  }
}

// ===========================================================================
// 2. PointerAbstractValueBasesAndMemoryValueDomain
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement,
     PointerAbstractValueBasesAndMemoryValueDomain) {
  // --- Part A: PointerAbstractValue with 20 distinct bases (> 8),
  //             mergePointerSet, and unsignedOffsetRange ---
  {
    PointerAbstractValue pv = PointerAbstractValue::singleton(
        1, Interval::point(0), Interval::point(16), /*nullable=*/false);
    for (uint32_t rid = 2; rid <= 20; ++rid) {
      pv = pv.mergePointerSet(PointerAbstractValue::singleton(
          rid, Interval::point(static_cast<int64_t>(rid)), Interval::point(16),
          /*nullable=*/false));
    }
    EXPECT_EQ(pv.kind, PointerAbstractValue::BaseKind::KnownSet);
    EXPECT_FALSE(pv.mayBeNull);
    EXPECT_EQ(pv.regionIds.size(), 20u);
    for (uint32_t rid = 1; rid <= 20; ++rid)
      EXPECT_EQ(pv.regionIds.count(rid), 1u) << "missing region " << rid;
    EXPECT_EQ(pv.offset, mkIv(0, 20));
    EXPECT_EQ(pv.allocBytes, Interval::point(16));

    // Merging with null preserves the known base set and sets mayBeNull.
    PointerAbstractValue nullablePv =
        pv.mergePointerSet(PointerAbstractValue::nullPtr());
    EXPECT_EQ(nullablePv.kind, PointerAbstractValue::BaseKind::KnownSet);
    EXPECT_TRUE(nullablePv.mayBeNull);
    EXPECT_EQ(nullablePv.regionIds.size(), 20u);

    // Exceeding kMaxTrackedBases (128) collapses soundly to BaseKind::Unknown.
    PointerAbstractValue overflowPv = pv;
    for (uint32_t rid = 21; rid <= PointerAbstractValue::kMaxTrackedBases + 1;
         ++rid) {
      overflowPv = overflowPv.mergePointerSet(
          PointerAbstractValue::singleton(rid, Interval::point(0)));
    }
    EXPECT_EQ(overflowPv.kind, PointerAbstractValue::BaseKind::Unknown);
    EXPECT_TRUE(overflowPv.regionIds.empty());

    // unsignedOffsetRange: non-negative 64-bit, negative 32-bit, negative 64-bit.
    const PointerAbstractValue nonNeg =
        PointerAbstractValue::singleton(1, mkIv(4, 12));
    EXPECT_EQ(nonNeg.unsignedOffsetRange(64), mkIv(4, 12));

    const PointerAbstractValue neg32 =
        PointerAbstractValue::singleton(1, mkIv(-8, -4));
    const int64_t mod32 = static_cast<int64_t>(uint64_t{1} << 32);
    EXPECT_EQ(neg32.unsignedOffsetRange(32), mkIv(mod32 - 8, mod32 - 4));

    const PointerAbstractValue neg64 =
        PointerAbstractValue::singleton(1, mkIv(-4, -1));
    const Interval u64 = neg64.unsignedOffsetRange(64);
    EXPECT_EQ(u64.lo, std::numeric_limits<int64_t>::max());
    EXPECT_FALSE(u64.hi.has_value());
  }

  // --- Part B: MemoryValueDomain<PackedOctagonDomain> store/load equality,
  //             cell-relocating memcpy, targeted atomicrmw, and pointerSets ---
  const char *ir = R"IR(
    target datalayout = "e-p:64:64-i64:64"
    @shared = global i32 0
    declare void @llvm.memcpy.p0i8.p0i8.i64(i8*, i8*, i64, i1)
    declare void @llvm.memset.p0i8.i64(i8*, i8, i64, i1)

    define i32 @rel_store_load(i32 %x) {
    entry:
      %p = alloca i32
      store i32 %x, i32* %p
      %y = load i32, i32* %p
      ret i32 %y
    }

    define i32 @rel_memcpy(i32 %x) {
    entry:
      %src = alloca i32
      %dst = alloca i32
      store i32 %x, i32* %src
      %src8 = bitcast i32* %src to i8*
      %dst8 = bitcast i32* %dst to i8*
      call void @llvm.memcpy.p0i8.p0i8.i64(i8* %dst8, i8* %src8, i64 4, i1 false)
      %y = load i32, i32* %dst
      ret i32 %y
    }

    define i32 @targeted_atomic() {
    entry:
      %local = alloca i32
      store i32 42, i32* %local
      store i32 7, i32* @shared
      %old = atomicrmw add i32* @shared, i32 1 seq_cst
      %lv = load i32, i32* %local
      %sv = load i32, i32* @shared
      ret i32 %lv
    }

    define i32* @ptr_set_range_write(i64 %i) {
    entry:
      %arr = alloca [4 x i32*]
      %arr8 = bitcast [4 x i32*]* %arr to i8*
      call void @llvm.memset.p0i8.i64(i8* %arr8, i8 0, i64 32, i1 false)
      %target = alloca i32
      %idx = and i64 %i, 3
      %slot = getelementptr inbounds [4 x i32*], [4 x i32*]* %arr, i64 0, i64 %idx
      store i32* %target, i32** %slot
      %loaded = load i32*, i32** %slot
      ret i32* %loaded
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "MemoryValueDomainTest");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa-ci");
  HeapRegionOracle oracle(*M, aa.get());
  MemoryValueDomain<PackedOctagonDomain> dom(
      PackedOctagonDomain(nullptr, aa.get(), &oracle), &oracle);

  // 1. Store/load relational equality: %y == %x (diff bound == 0).
  {
    Function *F = getFunctionChecked(*M, "rel_store_load");
    BasicBlock *entry = &F->getEntryBlock();
    const Value *x = findArgByName(*F, "x");
    const Instruction *y = findInstByName(*F, "y");
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);

    auto out = dom.post(Transition::makeEdge(0, entry, nullptr), dom.top());
    ASSERT_FALSE(dom.isBottom(out));
    EXPECT_EQ(dom.queryDiffBound(out, y, x), int64_t{0});
    EXPECT_EQ(dom.queryDiffBound(out, x, y), int64_t{0});
  }

  // 2. Cell-relocating memcpy preserves relational equality %y == %x.
  {
    Function *F = getFunctionChecked(*M, "rel_memcpy");
    BasicBlock *entry = &F->getEntryBlock();
    const Value *x = findArgByName(*F, "x");
    const Instruction *y = findInstByName(*F, "y");
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);

    auto out = dom.post(Transition::makeEdge(1, entry, nullptr), dom.top());
    ASSERT_FALSE(dom.isBottom(out));
    EXPECT_EQ(dom.queryDiffBound(out, y, x), int64_t{0});
    EXPECT_EQ(dom.queryDiffBound(out, x, y), int64_t{0});
  }

  // 3. Targeted atomicrmw invalidates @shared while preserving %local == 42.
  {
    Function *F = getFunctionChecked(*M, "targeted_atomic");
    BasicBlock *entry = &F->getEntryBlock();
    const Instruction *lv = findInstByName(*F, "lv");
    const Instruction *sv = findInstByName(*F, "sv");
    ASSERT_NE(lv, nullptr);
    ASSERT_NE(sv, nullptr);

    auto out = dom.post(Transition::makeEdge(2, entry, nullptr), dom.top());
    ASSERT_FALSE(dom.isBottom(out));
    EXPECT_EQ(dom.queryInterval(out, lv), Interval::point(42));
    // @shared was modified by atomicrmw: must not retain stale point 8.
    const Interval svIv = dom.queryInterval(out, sv);
    EXPECT_FALSE(svIv.isPoint());
    EXPECT_TRUE(svIv.containsZero());
    EXPECT_TRUE((!svIv.lo || *svIv.lo <= 9) && (!svIv.hi || *svIv.hi >= 9));
  }

  // 4. queryPointerSet retains %target after dynamic-index range write.
  {
    Function *F = getFunctionChecked(*M, "ptr_set_range_write");
    BasicBlock *entry = &F->getEntryBlock();
    const Instruction *arrInst = findInstByName(*F, "arr");
    const Instruction *targetInst = findInstByName(*F, "target");
    const Instruction *loaded = findInstByName(*F, "loaded");
    ASSERT_NE(arrInst, nullptr);
    ASSERT_NE(targetInst, nullptr);
    ASSERT_NE(loaded, nullptr);

    const auto arrRid = oracle.getCanonicalAllocationRegionId(*F, *arrInst);
    const auto targetRid =
        oracle.getCanonicalAllocationRegionId(*F, *targetInst);
    ASSERT_TRUE(arrRid.has_value());
    ASSERT_TRUE(targetRid.has_value());

    auto out = dom.post(Transition::makeEdge(3, entry, nullptr), dom.top());
    ASSERT_FALSE(dom.isBottom(out));
    const PointerAbstractValue pset = dom.queryPointerSet(out, *arrRid);
    EXPECT_EQ(pset.kind, PointerAbstractValue::BaseKind::KnownSet);
    EXPECT_TRUE(pset.mayBeNull);
    EXPECT_EQ(pset.regionIds.count(*targetRid), 1u);

    const PointerAbstractValue loadedPv = dom.queryPointer(out, loaded, &oracle);
    EXPECT_EQ(loadedPv.kind, PointerAbstractValue::BaseKind::KnownSet);
    EXPECT_EQ(loadedPv.regionIds.count(*targetRid), 1u);
  }
}

// ===========================================================================
// 3. UninitializedDomainByteSplittingAndMemcpy
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement, UninitializedDomainByteSplittingAndMemcpy) {
  const char *ir = R"IR(
    target datalayout = "e-p:64:64-i64:64"
    declare i8* @malloc(i64)
    declare i8* @calloc(i64, i64)
    declare void @llvm.memset.p0i8.i64(i8*, i8, i64, i1)
    declare void @llvm.memcpy.p0i8.p0i8.i64(i8*, i8*, i64, i1)

    define i64 @byte_split() {
    entry:
      %x = alloca i64
      %ld_uninit = load i64, i64* %x
      %p8 = bitcast i64* %x to i8*
      %lo_ptr = bitcast i8* %p8 to i32*
      store i32 1, i32* %lo_ptr
      %ld_lo = load i32, i32* %lo_ptr
      %hi_ptr8 = getelementptr inbounds i8, i8* %p8, i64 4
      %hi_ptr = bitcast i8* %hi_ptr8 to i32*
      %ld_hi_uninit = load i32, i32* %hi_ptr
      %ld_partial64 = load i64, i64* %x
      store i32 2, i32* %hi_ptr
      %ld_full64 = load i64, i64* %x
      ret i64 %ld_full64
    }

    define void @alloc_memset_memcpy() {
    entry:
      %m = call i8* @malloc(i64 8)
      %m32 = bitcast i8* %m to i32*
      %m_before = load i32, i32* %m32

      %c = call i8* @calloc(i64 1, i64 8)
      %c32 = bitcast i8* %c to i32*
      %c_val = load i32, i32* %c32

      call void @llvm.memset.p0i8.i64(i8* %m, i8 0, i64 8, i1 false)
      %m_after_memset = load i32, i32* %m32

      %src = alloca i64
      %src8 = bitcast i64* %src to i8*
      %src_lo = bitcast i8* %src8 to i32*
      store i32 7, i32* %src_lo
      %dst = alloca i64
      %dst8 = bitcast i64* %dst to i8*
      call void @llvm.memcpy.p0i8.p0i8.i64(i8* %dst8, i8* %src8, i64 8, i1 false)
      %dst_lo = bitcast i8* %dst8 to i32*
      %dst_hi8 = getelementptr inbounds i8, i8* %dst8, i64 4
      %dst_hi = bitcast i8* %dst_hi8 to i32*
      %v_dst_lo = load i32, i32* %dst_lo
      %v_dst_hi = load i32, i32* %dst_hi
      ret void
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "UninitializedByteSplit");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa-ci");
  HeapRegionOracle oracle(*M, aa.get());
  UninitializedDomain dom(nullptr, aa.get(), &oracle);
  const DataLayout &dl = M->getDataLayout();

  // --- Part A: alloca i64 byte-range splitting and coalescing ---
  {
    Function *F = getFunctionChecked(*M, "byte_split");
    BasicBlock *entry = &F->getEntryBlock();
    auto out = dom.applyBlockTransfer(entry, dom.top());
    ASSERT_FALSE(dom.isBottom(out));

    const auto *ldUninit = cast<LoadInst>(findInstByName(*F, "ld_uninit"));
    const auto *ldLo = cast<LoadInst>(findInstByName(*F, "ld_lo"));
    const auto *ldHiUninit = cast<LoadInst>(findInstByName(*F, "ld_hi_uninit"));
    const auto *ldPartial64 =
        cast<LoadInst>(findInstByName(*F, "ld_partial64"));
    const auto *ldFull64 = cast<LoadInst>(findInstByName(*F, "ld_full64"));

    EXPECT_EQ(UninitializedDomain::queryValue(out, ldUninit),
              UninitializedValue::uninitialized());
    EXPECT_EQ(UninitializedDomain::queryValue(out, ldLo),
              UninitializedValue::initialized());
    EXPECT_EQ(UninitializedDomain::queryValue(out, ldHiUninit),
              UninitializedValue::uninitialized());
    EXPECT_EQ(UninitializedDomain::queryValue(out, ldPartial64),
              UninitializedValue::uninitialized());
    EXPECT_EQ(UninitializedDomain::queryValue(out, ldFull64),
              UninitializedValue::initialized());

    // Also verify queryLoadInit right before ld_partial64 and ld_full64.
    auto beforePartial =
        dom.applyBlockTransfer(entry, dom.top(), nullptr, ldPartial64);
    EXPECT_EQ(
        UninitializedDomain::queryLoadInit(beforePartial, *ldPartial64, &oracle,
                                           dl),
        UninitializedValue::uninitialized());
    auto beforeFull =
        dom.applyBlockTransfer(entry, dom.top(), nullptr, ldFull64);
    EXPECT_EQ(
        UninitializedDomain::queryLoadInit(beforeFull, *ldFull64, &oracle, dl),
        UninitializedValue::initialized());
  }

  // --- Part B: malloc -> Uninitialized, calloc -> Initialized,
  //             memset -> Initialized, memcpy relocates init/uninit slices ---
  {
    Function *F = getFunctionChecked(*M, "alloc_memset_memcpy");
    BasicBlock *entry = &F->getEntryBlock();
    auto out = dom.applyBlockTransfer(entry, dom.top());
    ASSERT_FALSE(dom.isBottom(out));

    EXPECT_EQ(UninitializedDomain::queryValue(out, findInstByName(*F, "m_before")),
              UninitializedValue::uninitialized());
    EXPECT_EQ(UninitializedDomain::queryValue(out, findInstByName(*F, "c_val")),
              UninitializedValue::initialized());
    EXPECT_EQ(
        UninitializedDomain::queryValue(out,
                                        findInstByName(*F, "m_after_memset")),
        UninitializedValue::initialized());
    EXPECT_EQ(UninitializedDomain::queryValue(out, findInstByName(*F, "v_dst_lo")),
              UninitializedValue::initialized());
    EXPECT_EQ(UninitializedDomain::queryValue(out, findInstByName(*F, "v_dst_hi")),
              UninitializedValue::uninitialized());
  }
}

// ===========================================================================
// 4. LifetimeDomainUafDoubleFreeAndUseAfterReturn
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement,
     LifetimeDomainUafDoubleFreeAndUseAfterReturn) {
  const char *ir = R"IR(
    target datalayout = "e-p:64:64-i64:64"
    declare i8* @malloc(i64)
    declare void @free(i8*)

    define void @heap_lifetime(i1 %cond) {
    entry:
      %p = call i8* @malloc(i64 16)
      br i1 %cond, label %do_free, label %keep_live
    do_free:
      call void @free(i8* %p)
      br label %merge
    keep_live:
      br label %merge
    merge:
      ret void
    }

    define i32* @escape() {
    entry:
      %x = alloca i32
      ret i32* %x
    }

    define i32 @caller() {
    entry:
      %dangling = call i32* @escape()
      %v = load i32, i32* %dangling
      ret i32 %v
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "LifetimeUafUar");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa-ci");
  HeapRegionOracle oracle(*M, aa.get());
  LifetimeDomain dom(nullptr, aa.get(), &oracle);

  // --- Part A: malloc -> Allocated, free -> Deallocated, may-free -> Top ---
  {
    Function *F = getFunctionChecked(*M, "heap_lifetime");
    BasicBlock *entry = findBlockByName(*F, "entry");
    BasicBlock *doFree = findBlockByName(*F, "do_free");
    BasicBlock *keepLive = findBlockByName(*F, "keep_live");
    BasicBlock *merge = findBlockByName(*F, "merge");
    const Instruction *p = findInstByName(*F, "p");
    ASSERT_NE(entry, nullptr);
    ASSERT_NE(doFree, nullptr);
    ASSERT_NE(keepLive, nullptr);
    ASSERT_NE(merge, nullptr);
    ASSERT_NE(p, nullptr);

    auto afterAlloc =
        dom.post(Transition::makeEdge(0, entry, doFree), dom.top());
    ASSERT_FALSE(dom.isBottom(afterAlloc));
    const LifetimeValue lvAlloc =
        LifetimeDomain::queryPointerLifetime(afterAlloc, p, &oracle);
    EXPECT_EQ(lvAlloc, LifetimeValue::allocated());
    EXPECT_TRUE(lvAlloc.isDefinitelyAllocated());
    EXPECT_FALSE(lvAlloc.mayBeDeallocated());

    auto afterFree =
        dom.post(Transition::makeEdge(1, doFree, merge), afterAlloc);
    ASSERT_FALSE(dom.isBottom(afterFree));
    const LifetimeValue lvFreed =
        LifetimeDomain::queryPointerLifetime(afterFree, p, &oracle);
    EXPECT_EQ(lvFreed, LifetimeValue::deallocated());
    EXPECT_TRUE(lvFreed.isDefinitelyDeallocated());
    EXPECT_TRUE(lvFreed.mayBeDeallocated());

    auto afterKeep =
        dom.post(Transition::makeEdge(2, keepLive, merge), afterAlloc);
    const LifetimeValue lvKeep =
        LifetimeDomain::queryPointerLifetime(afterKeep, p, &oracle);
    EXPECT_EQ(lvKeep, LifetimeValue::allocated());

    auto atMerge = dom.join(afterFree, afterKeep);
    const LifetimeValue lvMerged =
        LifetimeDomain::queryPointerLifetime(atMerge, p, &oracle);
    EXPECT_TRUE(lvMerged.isTop());
    EXPECT_TRUE(lvMerged.mayBeDeallocated());
    EXPECT_TRUE(lvMerged.mayBeAllocated());
  }

  // --- Part B: Interprocedural escaping stack alloca (Use-After-Return) ---
  {
    Function *escapeFn = getFunctionChecked(*M, "escape");
    Function *callerFn = getFunctionChecked(*M, "caller");
    BasicBlock *callerEntry = &callerFn->getEntryBlock();
    const auto *callSite = cast<CallBase>(findInstByName(*callerFn, "dangling"));
    const Instruction *xAlloca = findInstByName(*escapeFn, "x");
    ASSERT_NE(callSite, nullptr);
    ASSERT_NE(xAlloca, nullptr);

    const auto xRid = oracle.getCanonicalAllocationRegionId(*escapeFn, *xAlloca);
    ASSERT_TRUE(xRid.has_value());

    const Transition callTrans = Transition::makeReturnSummary(
        10, callerEntry, callerEntry, 0, 1, escapeFn, callSite);
    auto calleeIn = dom.postCall(callTrans, dom.top());
    auto calleeSummary =
        dom.applyBlockTransfer(&escapeFn->getEntryBlock(), calleeIn);
    EXPECT_EQ(LifetimeDomain::queryRegionLifetime(calleeSummary, *xRid),
              LifetimeValue::allocated());

    auto afterReturn = dom.postReturn(callTrans, dom.top(), calleeSummary);
    ASSERT_FALSE(dom.isBottom(afterReturn));
    EXPECT_EQ(LifetimeDomain::queryRegionLifetime(afterReturn, *xRid),
              LifetimeValue::deallocated());
    EXPECT_EQ(
        LifetimeDomain::queryPointerLifetime(afterReturn, callSite, &oracle),
        LifetimeValue::deallocated());
  }
}

// ===========================================================================
// 5. PartitioningDomainDisjunctiveFlagCorrelation
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement,
     PartitioningDomainDisjunctiveFlagCorrelation) {
  const char *ir = R"IR(
    define i32 @correlated_flag(i1 %flag, i32 %x) {
    entry:
      br i1 %flag, label %then1, label %else1

    then1:
      br label %join1

    else1:
      br label %join1

    join1:
      %d = phi i32 [ 2, %then1 ], [ 0, %else1 ]
      br i1 %flag, label %then2, label %else2

    then2:
      %r = sdiv i32 %x, %d
      ret i32 %r

    else2:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "FlagCorrelation");
  Function *F = getFunctionChecked(*M, "correlated_flag");
  BasicBlock *join1 = findBlockByName(*F, "join1");
  BasicBlock *then2 = findBlockByName(*F, "then2");
  const Instruction *d = findInstByName(*F, "d");
  ASSERT_NE(join1, nullptr);
  ASSERT_NE(then2, nullptr);
  ASSERT_NE(d, nullptr);

  // Unpartitioned SplitWrappedIntervalDomain loses flag/value correlation:
  // d in [0, 2] at then2 (cannot prove d != 0).
  SplitWrappedIntervalDomain baseDom;
  auto unpartThen2 = analyzeTo(*F, *then2, baseDom.top(), baseDom);
  ASSERT_FALSE(baseDom.isBottom(unpartThen2));
  const Interval unpartIv =
      SplitWrappedIntervalDomain::queryInterval(unpartThen2, d);
  EXPECT_EQ(unpartIv, mkIv(0, 2));
  EXPECT_TRUE(unpartIv.containsZero());

  // PartitioningDomain<Transition, SplitWrappedIntervalDomain> keeps
  // (flag==1 => d==2) \/ (flag==0 => d==0) at join1 and proves d == 2 at then2!
  PartitioningDomain<Transition, SplitWrappedIntervalDomain> partDom(baseDom);
  auto partJoin1 = analyzeTo(*F, *join1, partDom.top(), partDom);
  ASSERT_FALSE(partDom.isBottom(partJoin1));
  EXPECT_EQ(partJoin1.size(), 2u);

  auto partThen2 = analyzeTo(*F, *then2, partDom.top(), partDom);
  ASSERT_FALSE(partDom.isBottom(partThen2));
  EXPECT_EQ(partThen2.size(), 1u);
  const Interval partIv =
      PartitioningDomain<Transition, SplitWrappedIntervalDomain>::queryInterval(
          partThen2, d);
  EXPECT_EQ(partIv, Interval::point(2));
  EXPECT_FALSE(partIv.containsZero());
}

// ===========================================================================
// 6. LegacyDomainCowSharingTargetedAtomicsAndMemcpy
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement,
     LegacyDomainCowSharingTargetedAtomicsAndMemcpy) {
  // --- Part A: COW mutation isolation across all 4 legacy state types ---
  {
    const char *cowIr = R"IR(
      define void @cow_vars(i32 %a, i32 %b) {
      entry:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, cowIr, "CowIsolation");
    Function *F = getFunctionChecked(*M, "cow_vars");
    const Value *a = findArgByName(*F, "a");
    const Value *b = findArgByName(*F, "b");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);

    // IntervalState COW isolation (scalars + regionMemory)
    {
      IntervalState s1;
      s1.set(a, mkIv(1, 10));
      s1.regionMemory().strongUpdate(RegionKey{1, 0, 4, false},
                                     Interval::point(7));
      IntervalState s2 = s1;
      EXPECT_EQ(s1, s2);
      s2.set(a, mkIv(20, 30));
      s2.set(b, Interval::point(5));
      s2.regionMemory().strongUpdate(RegionKey{1, 0, 4, false},
                                     Interval::point(99));
      EXPECT_FALSE(s1 == s2);
      EXPECT_EQ(s1.get(a), mkIv(1, 10));
      EXPECT_FALSE(s1.get(b).has_value());
      EXPECT_EQ(s1.regionMemory().lookup(RegionKey{1, 0, 4, false}),
                Interval::point(7));
      EXPECT_EQ(s2.get(a), mkIv(20, 30));
      EXPECT_EQ(s2.get(b), Interval::point(5));
      EXPECT_EQ(s2.regionMemory().lookup(RegionKey{1, 0, 4, false}),
                Interval::point(99));
    }

    // CongruenceState COW isolation
    {
      CongruenceState s1;
      s1.set(a, Congruence::create(4, 2));
      CongruenceState s2 = s1;
      EXPECT_EQ(s1, s2);
      s2.set(a, Congruence::constant(9));
      s2.set(b, Congruence::constant(3));
      EXPECT_FALSE(s1 == s2);
      EXPECT_EQ(s1.get(a), Congruence::create(4, 2));
      EXPECT_TRUE(s1.get(b).isTop());
      EXPECT_EQ(s2.get(a), Congruence::constant(9));
      EXPECT_EQ(s2.get(b), Congruence::constant(3));
    }

    // ExplicitValueState COW isolation
    {
      ExplicitValueState s1;
      s1.set(a, ExplicitValue::constant(42));
      ExplicitValueState s2 = s1;
      EXPECT_EQ(s1, s2);
      s2.set(a, ExplicitValue::constant(99));
      s2.set(b, ExplicitValue::constant(7));
      EXPECT_FALSE(s1 == s2);
      EXPECT_EQ(s1.get(a), ExplicitValue::constant(42));
      EXPECT_TRUE(s1.get(b)->isTop());
      EXPECT_EQ(s2.get(a), ExplicitValue::constant(99));
      EXPECT_EQ(s2.get(b), ExplicitValue::constant(7));
    }

    // NonZeroState COW isolation
    {
      NonZeroState s1;
      s1.set(a, NonZeroFact::NonZero);
      NonZeroState s2 = s1;
      EXPECT_EQ(s1, s2);
      s2.set(a, NonZeroFact::Zero);
      s2.set(b, NonZeroFact::NonZero);
      EXPECT_FALSE(s1 == s2);
      EXPECT_EQ(s1.get(a), NonZeroFact::NonZero);
      EXPECT_EQ(s1.get(b), NonZeroFact::Top);
      EXPECT_EQ(s2.get(a), NonZeroFact::Zero);
      EXPECT_EQ(s2.get(b), NonZeroFact::NonZero);
    }
  }

  // --- Part B: targeted atomicrmw + cell-relocating memcpy across all 4 domains ---
  {
    const char *ir = R"IR(
      target datalayout = "e-p:64:64-i64:64"
      @shared = global i32 0
      declare void @llvm.memcpy.p0i8.p0i8.i64(i8*, i8*, i64, i1)

      define i32 @atomic_and_memcpy() {
      entry:
        %local = alloca i32
        store i32 12, i32* %local
        store i32 8, i32* @shared
        %old = atomicrmw add i32* @shared, i32 1 seq_cst
        %lv = load i32, i32* %local
        %sv = load i32, i32* @shared

        %src = alloca [2 x i32]
        %dst = alloca [2 x i32]
        %src0 = getelementptr inbounds [2 x i32], [2 x i32]* %src, i64 0, i64 0
        %src1 = getelementptr inbounds [2 x i32], [2 x i32]* %src, i64 0, i64 1
        store i32 16, i32* %src0
        store i32 0, i32* %src1
        %src8 = bitcast [2 x i32]* %src to i8*
        %dst8 = bitcast [2 x i32]* %dst to i8*
        call void @llvm.memcpy.p0i8.p0i8.i64(i8* %dst8, i8* %src8, i64 8, i1 false)
        %dst0 = getelementptr inbounds [2 x i32], [2 x i32]* %dst, i64 0, i64 0
        %dst1 = getelementptr inbounds [2 x i32], [2 x i32]* %dst, i64 0, i64 1
        %c0 = load i32, i32* %dst0
        %c1 = load i32, i32* %dst1
        ret i32 %lv
      }
    )IR";

    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "LegacyAtomicMemcpy");
    Function *F = getFunctionChecked(*M, "atomic_and_memcpy");
    BasicBlock *entry = &F->getEntryBlock();
    const Instruction *lv = findInstByName(*F, "lv");
    const Instruction *sv = findInstByName(*F, "sv");
    const Instruction *c0 = findInstByName(*F, "c0");
    const Instruction *c1 = findInstByName(*F, "c1");
    ASSERT_NE(lv, nullptr);
    ASSERT_NE(sv, nullptr);
    ASSERT_NE(c0, nullptr);
    ASSERT_NE(c1, nullptr);

    auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa-ci");
    HeapRegionOracle oracle(*M, aa.get());
    const Transition edge = Transition::makeEdge(0, entry, nullptr);

    // 1. IntervalDomain
    {
      IntervalDomain dom(nullptr, aa.get(), &oracle);
      auto out = dom.post(edge, dom.top());
      ASSERT_FALSE(dom.isBottom(out));
      EXPECT_EQ(IntervalDomain::queryInterval(out, lv), Interval::point(12));
      EXPECT_TRUE(IntervalDomain::queryInterval(out, sv).isTop());
      EXPECT_EQ(IntervalDomain::queryInterval(out, c0), Interval::point(16));
      EXPECT_EQ(IntervalDomain::queryInterval(out, c1), Interval::point(0));
    }

    // 2. CongruenceDomain
    {
      CongruenceDomain dom(nullptr, aa.get(), &oracle);
      auto out = dom.post(edge, dom.top());
      ASSERT_FALSE(dom.isBottom(out));
      EXPECT_EQ(CongruenceDomain::queryCongruence(out, lv),
                Congruence::constant(12));
      EXPECT_TRUE(CongruenceDomain::queryCongruence(out, sv).isTop());
      EXPECT_EQ(CongruenceDomain::queryCongruence(out, c0),
                Congruence::constant(16));
      EXPECT_EQ(CongruenceDomain::queryCongruence(out, c1),
                Congruence::constant(0));
    }

    // 3. ExplicitValueDomain
    {
      ExplicitValueDomain dom(nullptr, aa.get(), &oracle);
      auto out = dom.post(edge, dom.top());
      ASSERT_FALSE(dom.isBottom(out));
      EXPECT_EQ(ExplicitValueDomain::queryConstant(out, lv), int64_t{12});
      EXPECT_FALSE(ExplicitValueDomain::queryConstant(out, sv).has_value());
      EXPECT_EQ(ExplicitValueDomain::queryConstant(out, c0), int64_t{16});
      EXPECT_EQ(ExplicitValueDomain::queryConstant(out, c1), int64_t{0});
    }

    // 4. NonZeroDomain
    {
      NonZeroDomain dom(nullptr, aa.get(), &oracle);
      auto out = dom.post(edge, dom.top());
      ASSERT_FALSE(dom.isBottom(out));
      EXPECT_EQ(NonZeroDomain::queryFact(out, lv), NonZeroFact::NonZero);
      EXPECT_EQ(NonZeroDomain::queryFact(out, sv), NonZeroFact::Top);
      EXPECT_EQ(NonZeroDomain::queryFact(out, c0), NonZeroFact::NonZero);
      EXPECT_EQ(NonZeroDomain::queryFact(out, c1), NonZeroFact::Zero);
    }
  }
}

// ===========================================================================
// 7. PropertyCheckerForwardBackwardWarningRefutation
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement,
     PropertyCheckerForwardBackwardWarningRefutation) {
  const char *ir = R"IR(
    define i8 @xor_guarded_div(i8 %x) {
    entry:
      %c = icmp ne i8 %x, 85
      br i1 %c, label %ok, label %exit
    ok:
      %y = xor i8 %x, 85
      %q = sdiv i8 100, %y
      ret i8 %q
    exit:
      ret i8 0
    }

    define i8 @xor_unguarded_div(i8 %x, i1 %flag) {
    entry:
      br i1 %flag, label %ok, label %exit
    ok:
      %y = xor i8 %x, 85
      %q = sdiv i8 100, %y
      ret i8 %q
    exit:
      ret i8 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "BackwardRefutation");
  Function *guardedFn = getFunctionChecked(*M, "xor_guarded_div");
  Function *unguardedFn = getFunctionChecked(*M, "xor_unguarded_div");
  const PropertyKind props[] = {PropertyKind::DivisionByZero};

  // Forward-only Interval cannot exclude interior point 85 from [-128, 127],
  // so %y = %x ^ 85 is Top => Warning.
  {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    opt.enableBackwardRefinement = false;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *guardedFn, props, opt);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.warning, 1u);
    EXPECT_EQ(dc.safe, 0u);
    EXPECT_EQ(dc.error, 0u);
  }

  // With backward refinement enabled, %y == 0 propagates backward through
  // xor(%x, 85) to %x == 85, contradicting branch guard %x != 85 => Bottom => Safe!
  {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    opt.enableBackwardRefinement = true;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *guardedFn, props, opt);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.safe, 1u);
    EXPECT_EQ(dc.warning, 0u);
    EXPECT_EQ(dc.error, 0u);
  }

  // Soundness check: genuinely unsafe division WITHOUT %x != 85 MUST NOT be
  // refuted even when enableBackwardRefinement is true.
  {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    opt.enableBackwardRefinement = true;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *unguardedFn, props, opt);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.warning, 1u);
    EXPECT_EQ(dc.safe, 0u);
    EXPECT_EQ(dc.error, 0u);
  }
}

// ===========================================================================
// 8. PropertyCheckerSafetyDomainsAndPartitionedEndToEnd
// ===========================================================================

TEST(PlasmaMemorySafetyAndRefinement,
     PropertyCheckerSafetyDomainsAndPartitionedEndToEnd) {
  const char *ir = R"IR(
    target datalayout = "e-p:64:64-i64:64"
    declare i8* @malloc(i64)
    declare void @free(i8*)
    declare void @__VERIFIER_assert(i32)

    define i8 @definite_uaf() {
    entry:
      %p = call i8* @malloc(i64 8)
      call void @free(i8* %p)
      %v = load i8, i8* %p
      ret i8 %v
    }

    define void @definite_double_free() {
    entry:
      %p = call i8* @malloc(i64 8)
      call void @free(i8* %p)
      call void @free(i8* %p)
      ret void
    }

    define i32 @valid_heap_and_stack() {
    entry:
      %s = alloca i32
      store i32 7, i32* %s
      %sv = load i32, i32* %s
      %p = call i8* @malloc(i64 8)
      %p32 = bitcast i8* %p to i32*
      store i32 %sv, i32* %p32
      %hv = load i32, i32* %p32
      call void @free(i8* %p)
      ret i32 %hv
    }

    define i32 @uninit_stack_read() {
    entry:
      %x = alloca i32
      %v = load i32, i32* %x
      ret i32 %v
    }

    define i32 @init_stack_read() {
    entry:
      %x = alloca i32
      store i32 42, i32* %x
      %v = load i32, i32* %x
      ret i32 %v
    }

    define i32 @partitioned_div(i1 %flag, i32 %x) {
    entry:
      br i1 %flag, label %t1, label %f1
    t1:
      br label %join1
    f1:
      br label %join1
    join1:
      %d = phi i32 [ 2, %t1 ], [ 0, %f1 ]
      br i1 %flag, label %t2, label %f2
    t2:
      %q = sdiv i32 %x, %d
      ret i32 %q
    f2:
      ret i32 0
    }

    define void @memory_octagon_copy_assert(i32 %x) {
    entry:
      %p = alloca i32
      store i32 %x, i32* %p
      %y = load i32, i32* %p
      %eq = icmp eq i32 %y, %x
      %cond = zext i1 %eq to i32
      call void @__VERIFIER_assert(i32 %cond)
      ret void
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "PropertyCheckerEndToEnd");

  // --- 1. UseAfterFree & DoubleFree ---
  {
    Function *uafFn = getFunctionChecked(*M, "definite_uaf");
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    const PropertyKind uafProps[] = {PropertyKind::UseAfterFree};
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *uafFn, uafProps, opt);
    const auto &uc = rep.byProperty.at(PropertyKind::UseAfterFree);
    EXPECT_EQ(uc.error, 1u);
    EXPECT_EQ(uc.safe, 0u);
    EXPECT_EQ(uc.warning, 0u);
  }

  {
    Function *dfFn = getFunctionChecked(*M, "definite_double_free");
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    const PropertyKind dfProps[] = {PropertyKind::DoubleFree};
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *dfFn, dfProps, opt);
    const auto &dc = rep.byProperty.at(PropertyKind::DoubleFree);
    EXPECT_EQ(dc.safe, 1u);
    EXPECT_EQ(dc.error, 1u);
    EXPECT_EQ(dc.warning, 0u);
  }

  {
    Function *validFn = getFunctionChecked(*M, "valid_heap_and_stack");
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    const PropertyKind props[] = {PropertyKind::UseAfterFree,
                                  PropertyKind::DoubleFree};
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *validFn, props, opt);
    const auto &uc = rep.byProperty.at(PropertyKind::UseAfterFree);
    EXPECT_GE(uc.safe, 4u);
    EXPECT_EQ(uc.error, 0u);
    EXPECT_EQ(uc.warning, 0u);

    const auto &dc = rep.byProperty.at(PropertyKind::DoubleFree);
    EXPECT_EQ(dc.safe, 1u);
    EXPECT_EQ(dc.error, 0u);
    EXPECT_EQ(dc.warning, 0u);
  }

  // --- 2. UninitializedRead ---
  {
    Function *uninitFn = getFunctionChecked(*M, "uninit_stack_read");
    Function *initFn = getFunctionChecked(*M, "init_stack_read");
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    const PropertyKind urProps[] = {PropertyKind::UninitializedRead};

    PropertyCheckReport uninitRep =
        analyzeFunctionProperties(*M, *uninitFn, urProps, opt);
    const auto &ucBad = uninitRep.byProperty.at(PropertyKind::UninitializedRead);
    EXPECT_EQ(ucBad.error, 1u);
    EXPECT_EQ(ucBad.safe, 0u);
    EXPECT_EQ(ucBad.warning, 0u);

    PropertyCheckReport initRep =
        analyzeFunctionProperties(*M, *initFn, urProps, opt);
    const auto &ucGood = initRep.byProperty.at(PropertyKind::UninitializedRead);
    EXPECT_EQ(ucGood.safe, 1u);
    EXPECT_EQ(ucGood.error, 0u);
    EXPECT_EQ(ucGood.warning, 0u);
  }

  // --- 3. "PartitionedSplitWrapped" proving correlated-flag division Safe ---
  {
    Function *partFn = getFunctionChecked(*M, "partitioned_div");
    const PropertyKind divProps[] = {PropertyKind::DivisionByZero};

    PlasmaPropertyOptions partOpt;
    partOpt.abstractDomain = "PartitionedSplitWrapped";
    partOpt.enableBackwardRefinement = false;
    PropertyCheckReport partRep =
        analyzeFunctionProperties(*M, *partFn, divProps, partOpt);
    const auto &dcPart = partRep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dcPart.safe, 1u);
    EXPECT_EQ(dcPart.warning, 0u);
    EXPECT_EQ(dcPart.error, 0u);

    // Unpartitioned SplitWrapped cannot prove correlated flag safe.
    PlasmaPropertyOptions baseOpt;
    baseOpt.abstractDomain = "SplitWrapped";
    baseOpt.enableBackwardRefinement = false;
    PropertyCheckReport baseRep =
        analyzeFunctionProperties(*M, *partFn, divProps, baseOpt);
    const auto &dcBase = baseRep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dcBase.warning, 1u);
    EXPECT_EQ(dcBase.safe, 0u);
  }

  // --- 4. "MemoryPackedOctagon" proving assertion after store/load copy Safe ---
  {
    Function *octFn = getFunctionChecked(*M, "memory_octagon_copy_assert");
    const PropertyKind assertProps[] = {PropertyKind::Assertion};

    PlasmaPropertyOptions memOctOpt;
    memOctOpt.abstractDomain = "MemoryPackedOctagon";
    memOctOpt.enableBackwardRefinement = false;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *octFn, assertProps, memOctOpt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u);
    EXPECT_EQ(ac.warning, 0u);
    EXPECT_EQ(ac.error, 0u);
  }
}

//===----------------------------------------------------------------------===//
// Test 9: PackedOctagon union/widening unary preservation, pointer delegation,
//         and PackedOctagonSplitWrapped / PackedOctagonSplitWrappedKnownBits
//===----------------------------------------------------------------------===//

TEST(PlasmaMemorySafetyAndRefinement,
     PackedOctagonWideningPointerDelegationAndSplitWrappedProduct) {
  static constexpr const char *kIR = R"IR(
    declare void @__assert_fail()

    define i32 @loop_with_pack_and_guarded_div(i32 %n, i32* %p) {
    entry:
      %n_ok = icmp sge i32 %n, 15
      br i1 %n_ok, label %check_p, label %early
    early:
      ret i32 0
    check_p:
      %p_ok = icmp ne i32* %p, null
      br i1 %p_ok, label %loop.hdr, label %early
    loop.hdr:
      %i = phi i32 [ 0, %check_p ], [ %i.next, %loop.body ]
      %cond = icmp slt i32 %i, %n
      br i1 %cond, label %loop.body, label %after
    loop.body:
      %val = load i32, i32* %p, align 4
      %sum = add i32 %val, %i
      %i.next = add nsw i32 %i, 1
      br label %loop.hdr
    after:
      %q = srem i32 100, %n
      %after_v = load i32, i32* %p, align 4
      %mask = and i32 %after_v, 7
      %sh = shl i32 1, %mask
      %res = add i32 %q, %sh
      ret i32 %res
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, kIR, "PackedOctagonSplitWrapped");
  ASSERT_NE(M, nullptr);
  Function *F = getFunctionChecked(*M, "loop_with_pack_and_guarded_div");

  // 1. Direct unit test of PackedOctagonState::join & widen when pack
  //    structure differs while a unary variable changes (regression for
  //    stale unary overwrite in packedUnionOp).
  {
    const Value *argN = F->getArg(0);
    const Value *iPhi = findInstByName(*F, "i");
    const Value *sumInst = findInstByName(*F, "sum");
    const Value *valInst = findInstByName(*F, "val");
    ASSERT_NE(iPhi, nullptr);
    ASSERT_NE(sumInst, nullptr);
    ASSERT_NE(valInst, nullptr);

    PackedOctagonState a(false);
    PackedOctagonDomain::refineInterval(a, iPhi, Interval::point(0));
    PackedOctagonDomain::refineInterval(a, argN, Interval{15, std::nullopt, false});

    // `b` introduces a relational pack between `val` and `sum` (so packsRoot
    // differs from `a`) AND updates unary `i` from 0 to 1.
    PackedOctagonState b(false);
    PackedOctagonDomain::refineInterval(b, iPhi, Interval::point(1));
    PackedOctagonDomain::refineInterval(b, argN, Interval{15, std::nullopt, false});
    LinearExpression diffExpr;
    diffExpr.terms[sumInst] = 1;
    diffExpr.terms[valInst] = -1;
    PackedOctagonDomain::addConstraints(
        b, {LinearConstraint{diffExpr, LinearRelation::Equal}});
    ASSERT_NE(a.packs().packCount(), b.packs().packCount());

    PackedOctagonState joined = a.join(b);
    const Interval iJoined = PackedOctagonDomain::queryInterval(joined, iPhi);
    EXPECT_EQ(iJoined, (Interval{0, 1, false}));
    EXPECT_EQ(PackedOctagonDomain::queryInterval(joined, argN),
              (Interval{15, std::nullopt, false}));

    PackedOctagonState widened = a.widen(b);
    const Interval iWidened = PackedOctagonDomain::queryInterval(widened, iPhi);
    EXPECT_TRUE(iWidened.lo.has_value() && *iWidened.lo == 0);
    EXPECT_FALSE(iWidened.hi.has_value());
    EXPECT_TRUE(b.isContainedIn(widened));
  }

  // 2. Pointer-interval null/non-null delegation in PackedOctagonDomain.
  {
    const Value *argP = F->getArg(1);
    PackedOctagonState st(false);
    PackedOctagonDomain::refineInterval(st, argP, Interval{1, std::nullopt, false});
    PointerAbstractValue pv = PackedOctagonDomain::queryPointer(st, argP, nullptr);
    EXPECT_TRUE(pv.isDefinitelyNonNull());

    PackedOctagonState stNull(false);
    PackedOctagonDomain::refineInterval(stNull, argP, Interval::point(0));
    PointerAbstractValue pvNull =
        PackedOctagonDomain::queryPointer(stNull, argP, nullptr);
    EXPECT_TRUE(pvNull.isDefinitelyNull());
    EXPECT_EQ(PackedOctagonDomain::queryPtrRemainingBytes(stNull, argP, nullptr),
              Interval::point(0));
  }

  // 3. End-to-end PropertyChecker verification across PackedOctagon,
  //    PackedOctagonSplitWrapped, and PackedOctagonSplitWrappedKnownBits.
  const PropertyKind props[] = {PropertyKind::DivisionByZero,
                                PropertyKind::NullDereference,
                                PropertyKind::ShiftOutOfBounds};
  for (const char *domName : {"PackedOctagon", "PackedOctagonSplitWrapped",
                              "PackedOctagonSplitWrappedKnownBits"}) {
    PlasmaPropertyOptions opts;
    opts.abstractDomain = domName;
    opts.enableBackwardRefinement = false;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opts);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u)
        << domName;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::DivisionByZero).warning, 0u)
        << domName;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::NullDereference).safe, 2u)
        << domName;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::NullDereference).warning, 0u)
        << domName;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::ShiftOutOfBounds).safe, 1u)
        << domName;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::ShiftOutOfBounds).warning, 0u)
        << domName;
  }
}

//===----------------------------------------------------------------------===//
// Test 10: Null pointer narrowing soundness across Octagon, PackedOctagon,
//          Gauge, and MemoryPackedOctagon (interprocedural regression)
//===----------------------------------------------------------------------===//

TEST(PlasmaMemorySafetyAndRefinement,
     NullPointerNarrowingDoesNotCollapseToBottomInterprocedurally) {
  static constexpr const char *kIR = R"IR(
    @g_null_ptr = dso_local global i8* null, align 8

    define dso_local void @touch_global(i8* %p) {
    entry:
      store i8* %p, i8** @g_null_ptr, align 8
      ret void
    }

    define dso_local i32 @loop_callee(i32 %n) {
    entry:
      br label %for.cond
    for.cond:
      %i = phi i32 [ 1, %entry ], [ %inc, %for.inc ]
      %shl = shl i32 1, %i
      %cmp = icmp slt i32 %shl, %n
      br i1 %cmp, label %for.inc, label %for.end
    for.inc:
      %inc = add nsw i32 %i, 1
      br label %for.cond
    for.end:
      ret i32 %i
    }

    define dso_local i32 @main(i32 %x) {
    entry:
      %ok = icmp sge i32 %x, 15
      br i1 %ok, label %body, label %early
    early:
      ret i32 0
    body:
      %w = call i32 @loop_callee(i32 %x)
      %res = mul nsw i32 3, %w
      ret i32 %res
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, kIR, "NullPtrNarrowingRegression");
  ASSERT_NE(M, nullptr);
  Function *mainFn = getFunctionChecked(*M, "main");
  const Value *gNull = M->getNamedGlobal("g_null_ptr");
  ASSERT_NE(gNull, nullptr);

  const std::vector<int64_t> thresholds = {0, 1, 15, 31};
  const RegionKey nullCell{1, 0, 8, false};

  // 1. Direct lattice check: narrowing nullPtr() with nullPtr() must stay
  //    non-bottom and preserve nullPtr().
  {
    OctagonState oct(false);
    oct.setPointer(gNull, PointerAbstractValue::nullPtr());
    oct.pointerRegionMemory().strongUpdate(nullCell,
                                           PointerAbstractValue::nullPtr());
    OctagonState n1 = oct.narrowWithThresholds(oct, thresholds);
    OctagonState n2 = oct.narrowDescending(oct);
    EXPECT_FALSE(n1.isBottom());
    EXPECT_FALSE(n2.isBottom());
    EXPECT_TRUE(n1.getPointer(gNull)->isDefinitelyNull());
    EXPECT_TRUE(n2.getPointer(gNull)->isDefinitelyNull());
    EXPECT_TRUE(n1.pointerRegionMemory().lookup(nullCell).isDefinitelyNull());
  }
  {
    PackedOctagonState po(false);
    po.setPointer(gNull, PointerAbstractValue::nullPtr());
    po.pointerRegionMemory().strongUpdate(nullCell,
                                          PointerAbstractValue::nullPtr());
    PackedOctagonState n1 = po.narrowWithThresholds(po, thresholds);
    PackedOctagonState n2 = po.narrowDescending(po);
    EXPECT_FALSE(n1.isBottom());
    EXPECT_FALSE(n2.isBottom());
    EXPECT_TRUE(n1.getPointer(gNull)->isDefinitelyNull());
    EXPECT_TRUE(n2.getPointer(gNull)->isDefinitelyNull());
    EXPECT_TRUE(n1.pointerRegionMemory().lookup(nullCell).isDefinitelyNull());
  }
  {
    GaugeDomain gDom;
    GaugeState gs(false);
    gs.setPointer(gNull, PointerAbstractValue::nullPtr());
    GaugeState n = gDom.narrow(gs, gs);
    EXPECT_FALSE(n.isBottom());
    ASSERT_TRUE(n.getPointer(gNull).has_value());
    EXPECT_TRUE(n.getPointer(gNull)->isDefinitelyNull());
  }
  {
    PackedOctagonDomain poDom;
    MemoryPackedOctagonDomain memDom(std::move(poDom));
    MemoryPackedOctagonState ms = memDom.top();
    ms.pointerMemory.strongUpdate(nullCell, PointerAbstractValue::nullPtr());
    MemoryPackedOctagonState n =
        memDom.narrowWithThresholds(ms, ms, thresholds);
    EXPECT_FALSE(memDom.isBottom(n));
    EXPECT_TRUE(n.pointerMemory.lookup(nullCell).isDefinitelyNull());
  }

  // 2. Interprocedural PropertyChecker check: neither loop_callee nor
  //    main::body's post-call arithmetic may be falsely marked Unreachable.
  const PropertyKind props[] = {PropertyKind::SignedIntOverflow};
  for (const char *domName : {"Octagon", "PackedOctagon",
                              "PackedOctagonSplitWrapped",
                              "MemoryPackedOctagon"}) {
    PlasmaPropertyOptions opts;
    opts.abstractDomain = domName;
    opts.interprocedural = true;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *mainFn, props, opts);
    const auto &oc = rep.byProperty.at(PropertyKind::SignedIntOverflow);
    EXPECT_EQ(oc.unreachable, 0u) << domName;
    EXPECT_EQ(oc.total(), 2u) << domName;
  }
}

TEST(PlasmaMemorySafetyAndRefinement,
     InterproceduralCallocWrapperFoldsCallerRecentPointers) {
  const char *ir = R"(
    %struct.Pair = type { i32, i32 }
    declare noalias i8* @calloc(i64, i64)

    define i8* @my_calloc(i64 %n, i64 %sz) {
    entry:
      %p = call noalias i8* @calloc(i64 %n, i64 %sz)
      ret i8* %p
    }

    define i32 @main(i32 %x) {
    entry:
      %raw1 = call i8* @my_calloc(i64 1, i64 8)
      %p1 = bitcast i8* %raw1 to %struct.Pair*
      %a1 = getelementptr inbounds %struct.Pair, %struct.Pair* %p1, i32 0, i32 0
      %b1 = getelementptr inbounds %struct.Pair, %struct.Pair* %p1, i32 0, i32 1
      store i32 10, i32* %a1, align 4
      store i32 20, i32* %b1, align 4
      %raw2 = call i8* @my_calloc(i64 1, i64 8)
      %p2 = bitcast i8* %raw2 to %struct.Pair*
      %diff = icmp ne %struct.Pair* %p1, %p2
      br i1 %diff, label %distinct, label %done

    distinct:
      %va = load i32, i32* %a1, align 4
      %vb = load i32, i32* %b1, align 4
      %lt = icmp slt i32 %va, %vb
      br i1 %lt, label %body, label %done

    body:
      %q = sdiv i32 %x, 2
      ret i32 %q

    done:
      ret i32 0
    }
  )";

  llvm::LLVMContext ctx;
  auto M = parseModule(ctx, ir);
  ASSERT_NE(M, nullptr);
  const llvm::Function *mainFn = M->getFunction("main");
  ASSERT_NE(mainFn, nullptr);

  const PropertyKind props[] = {PropertyKind::DivisionByZero};
  for (const char *domName : {"Interval", "SplitWrapped", "Octagon",
                              "PackedOctagon", "PackedOctagonSplitWrapped"}) {
    PlasmaPropertyOptions opts;
    opts.abstractDomain = domName;
    opts.interprocedural = true;
    opts.engine = PlasmaEngineKind::Wto;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *mainFn, props, opts);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.total(), 1u) << domName;
    EXPECT_EQ(dc.unreachable, 0u) << domName;
    EXPECT_EQ(dc.safe, 1u) << domName;
  }
}

TEST(PlasmaMemorySafetyAndRefinement,
     SingletonGlobalFieldsRespectTransitiveWritesAndCallerInputs) {
  LLVMContext ctx;
  auto M = parseModule(ctx, R"(
    @state = internal global {i32, i32} zeroinitializer
    @flag = global i32 0
    declare void @__VERIFIER_assert(i1)
    define void @unused() {
      store i32 1, i32* @flag
      ret void
    }
    define internal void @update() {
      %a = load i32, i32* getelementptr ({i32, i32}, {i32, i32}* @state, i32 0, i32 0)
      store i32 %a, i32* getelementptr ({i32, i32}, {i32, i32}* @state, i32 0, i32 1)
      ret void
    }
    define internal void @wrapper() {
      call void @update()
      ret void
    }
    define i32 @main() {
      store i32 7, i32* getelementptr ({i32, i32}, {i32, i32}* @state, i32 0, i32 0)
      call void @wrapper()
      %x = load i32, i32* getelementptr ({i32, i32}, {i32, i32}* @state, i32 0, i32 0)
      %y = load i32, i32* getelementptr ({i32, i32}, {i32, i32}* @state, i32 0, i32 1)
      %z = load i32, i32* @flag
      %same = icmp eq i32 %x, 7
      %copy = icmp eq i32 %y, 7
      %initial = icmp eq i32 %z, 0
      call void @__VERIFIER_assert(i1 %same)
      call void @__VERIFIER_assert(i1 %copy)
      call void @__VERIFIER_assert(i1 %initial)
      ret i32 0
    }
  )");
  ASSERT_TRUE(M);
  auto *main = M->getFunction("main");
  auto *wrapper = M->getFunction("wrapper");
  HeapRegionOracle oracle(*M);
  oracle.prepareGlobalScalars(*main);
  auto effect = [&](StringRef name) {
    const auto *load = cast<LoadInst>(findInstByName(*main, name));
    auto ra = oracle.resolveAccess(*main, load, load->getPointerOperand(), 4);
    EXPECT_TRUE(ra.canStrongUpdate());
    return oracle.scalarEffect(*wrapper, ra.targets.at(0));
  };
  EXPECT_EQ(effect("x"), HeapRegionOracle::ScalarEffect::ReadOnly);
  EXPECT_EQ(effect("y"), HeapRegionOracle::ScalarEffect::Modified);
  EXPECT_EQ(effect("z"), HeapRegionOracle::ScalarEffect::Unused);
  for (const char *domain : {"Interval", "KnownBits", "SplitWrappedKnownBits",
                             "Zone", "PackedZone", "Octagon", "PackedOctagon"}) {
    PlasmaPropertyOptions opts;
    opts.abstractDomain = domain;
    auto rep = analyzeInterproceduralProperties(
        *M, {main}, {PropertyKind::Assertion}, opts);
    EXPECT_EQ(rep.totals.safe, 3u) << domain;
  }
}

TEST(PlasmaMemorySafetyAndRefinement, OpaqueAndEscapedWritesAreNotFramed) {
  LLVMContext ctx;
  auto M = parseModule(ctx, R"(
    @external_state = global i32 0
    @private_state = internal global i32 0
    declare void @opaque(i32*)
    declare void @__VERIFIER_assert(i1)
    define i32 @main() {
      call void @opaque(i32* @private_state)
      %a = load i32, i32* @external_state
      %b = load i32, i32* @private_state
      %x = icmp eq i32 %a, 0
      %y = icmp eq i32 %b, 0
      call void @__VERIFIER_assert(i1 %x)
      call void @__VERIFIER_assert(i1 %y)
      ret i32 0
    }
  )");
  ASSERT_TRUE(M);
  auto rep = analyzeInterproceduralProperties(
      *M, {M->getFunction("main")}, {PropertyKind::Assertion}, {});
  EXPECT_EQ(rep.totals.warning, 2u);
}

TEST(PlasmaMemorySafetyAndRefinement, PairedBoundsAcrossSelectAndCalls) {
  LLVMContext ctx;
  auto M = parseModule(ctx, R"(
    define internal void @read(i8* %p) {
      %addr = bitcast i8* %p to i32*
      %v = load i32, i32* %addr, align 1
      ret void
    }
    define i32 @main(i1 %c) {
      %a = alloca i8, i64 8
      %b = alloca i8, i64 64
      %p = getelementptr i8, i8* %a, i64 4
      %q = getelementptr i8, i8* %b, i64 60
      %both = select i1 %c, i8* %p, i8* %q
      call void @read(i8* %both)
      call void @read(i8* %b)
      %one_short = getelementptr i8, i8* %both, i64 1
      %addr = bitcast i8* %one_short to i32*
      %v = load i32, i32* %addr, align 1
      ret i32 %v
    }
  )");
  ASSERT_TRUE(M);
  auto *main = M->getFunction("main");
  auto *read = M->getFunction("read");
  HeapRegionOracle oracle(*M);
  oracle.prepareGlobalScalars(*main);
  auto input = oracle.getPointerObjectFacts(*read, read->getArg(0));
  EXPECT_EQ(input.minRemainingBytes, 4u);
  EXPECT_FALSE(input.exactRemainingBytes);
  auto bad = oracle.getPointerObjectFacts(*main, findInstByName(*main, "addr"));
  EXPECT_EQ(bad.minRemainingBytes, 3u);
  auto rep = analyzeInterproceduralProperties(
      *M, {main}, {PropertyKind::BufferOverflow}, {});
  EXPECT_EQ(rep.totals.safe, 1u);
  EXPECT_EQ(rep.totals.potentialViolations(), 1u);
}

TEST(PlasmaMemorySafetyAndRefinement, UnknownPointerArmsBlockSizeProofs) {
  LLVMContext ctx;
  auto M = parseModule(ctx, R"(
    define internal void @take(i8* %ptr) {
      ret void
    }
    define i32 @main(i1 %c, i8* %unknown) {
    entry:
      %a = alloca i8, i64 16
      call void @take(i8* %a)
      call void @take(i8* %unknown)
      br i1 %c, label %left, label %join
    left:
      %end = getelementptr i8, i8* %a, i64 14
      br label %join
    join:
      %p = phi i8* [ %a, %entry ], [ %end, %left ]
      %q = select i1 %c, i8* %p, i8* %unknown
      ret i32 0
    }
  )");
  ASSERT_TRUE(M);
  auto *main = M->getFunction("main");
  auto *take = M->getFunction("take");
  HeapRegionOracle oracle(*M);
  oracle.prepareGlobalScalars(*main);
  EXPECT_EQ(oracle.getPointerObjectFacts(*main, findInstByName(*main, "p"))
                .minRemainingBytes, 2u);
  EXPECT_FALSE(oracle.getPointerObjectFacts(*main, findInstByName(*main, "q"))
                   .minRemainingBytes);
  EXPECT_FALSE(oracle.getPointerObjectFacts(*take, take->getArg(0))
                   .minRemainingBytes);
}

TEST(PlasmaMemorySafetyAndRefinement,
     ModRefFramingAndWrapperExemptionPreserveUnmodifiedGlobalsAndAllocs) {
  const char *ir = R"(
    @g1 = global i32 0, align 4
    @g2 = global i32 0, align 4
    declare noalias i8* @calloc(i64, i64)

    define i8* @my_calloc(i64 %n, i64 %sz) {
    entry:
      %p = call noalias i8* @calloc(i64 %n, i64 %sz)
      %isNull = icmp eq i8* %p, null
      br i1 %isNull, label %fail, label %ok
    fail:
      unreachable
    ok:
      ret i8* %p
    }

    define void @touch_g2(i32 %k) {
    entry:
      br label %loop
    loop:
      %i = phi i32 [ 0, %entry ], [ %next, %loop ]
      store i32 %i, i32* @g2, align 4
      %next = add i32 %i, 1
      %cond = icmp slt i32 %next, %k
      br i1 %cond, label %loop, label %exit
    exit:
      ret void
    }

    define i32 @main(i32 %x, i32 %k) {
    entry:
      store i32 7, i32* @g1, align 4
      %raw = call i8* @my_calloc(i64 4, i64 4)
      %arr = bitcast i8* %raw to i32*
      call void @touch_g2(i32 1)
      call void @touch_g2(i32 2)
      call void @touch_g2(i32 3)
      call void @touch_g2(i32 %k)
      %v1 = load i32, i32* @g1, align 4
      %q = sdiv i32 %x, %v1
      %elem = getelementptr inbounds i32, i32* %arr, i64 2
      store i32 %q, i32* %elem, align 4
      ret i32 %q
    }
  )";

  llvm::LLVMContext ctx;
  auto M = parseModule(ctx, ir);
  ASSERT_NE(M, nullptr);
  const llvm::Function *mainFn = M->getFunction("main");
  ASSERT_NE(mainFn, nullptr);

  const PropertyKind props[] = {PropertyKind::DivisionByZero,
                                PropertyKind::NullDereference,
                                PropertyKind::BufferOverflow};
  for (const char *domName : {"Interval", "SplitWrapped", "PackedOctagon"}) {
    PlasmaPropertyOptions opts;
    opts.abstractDomain = domName;
    opts.interprocedural = true;
    opts.engine = PlasmaEngineKind::Wto;
    opts.maxCallCacheEntries = 1;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *mainFn, props, opts);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.total(), 1u) << domName;
    EXPECT_EQ(dc.safe, 1u) << domName;
    EXPECT_EQ(dc.unreachable, 0u) << domName;

    const auto &nc = rep.byProperty.at(PropertyKind::NullDereference);
    EXPECT_EQ(nc.warning, 0u) << domName;
    EXPECT_EQ(nc.unreachable, 0u) << domName;

    const auto &bc = rep.byProperty.at(PropertyKind::BufferOverflow);
    EXPECT_EQ(bc.warning, 0u) << domName;
    EXPECT_EQ(bc.unreachable, 0u) << domName;
  }
}

TEST(PlasmaMemorySafetyAndRefinement,
     DynamicIndexIntoConstantGlobalArrayDoesNotReadElementZero) {
  const char *ir = R"(
    @ascii_tbl = private unnamed_addr constant [4 x i8] c"\00\08\00\08", align 1

    define i32 @is_space(i32 %c) {
    entry:
      %oob = icmp ugt i32 %c, 3
      br i1 %oob, label %done, label %lookup
    lookup:
      %idx = zext i32 %c to i64
      %ptr = getelementptr inbounds [4 x i8], [4 x i8]* @ascii_tbl, i64 0, i64 %idx
      %b = load i8, i8* %ptr, align 1
      %m = and i8 %b, 8
      %z = zext i8 %m to i32
      br label %done
    done:
      %res = phi i32 [ %z, %lookup ], [ 0, %entry ]
      ret i32 %res
    }

    define i32 @main(i32 %c, i32 %x) {
    entry:
      %sp = call i32 @is_space(i32 %c)
      %nz = icmp ne i32 %sp, 0
      br i1 %nz, label %then, label %else
    then:
      %q = sdiv i32 %x, 2
      ret i32 %q
    else:
      ret i32 0
    }
  )";

  llvm::LLVMContext ctx;
  auto M = parseModule(ctx, ir);
  ASSERT_NE(M, nullptr);
  const llvm::Function *mainFn = M->getFunction("main");
  ASSERT_NE(mainFn, nullptr);

  const PropertyKind props[] = {PropertyKind::DivisionByZero};
  for (const char *domName : {"Interval", "SplitWrapped", "PackedOctagon"}) {
    PlasmaPropertyOptions opts;
    opts.abstractDomain = domName;
    opts.interprocedural = true;
    opts.engine = PlasmaEngineKind::Wto;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *mainFn, props, opts);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.total(), 1u) << domName;
    EXPECT_EQ(dc.unreachable, 0u) << domName;
    EXPECT_EQ(dc.safe, 1u) << domName;
  }
}

} // namespace
