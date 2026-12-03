#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "TestUtils/LLVMHelpers.h"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::unittest;
using namespace symabs_ai;

namespace {

const char *accessIR = R"IR(
  target datalayout = "e-p:64:64-i64:64"
  @data = internal global [64 x i8] zeroinitializer
  define void @access(i64 %index) {
    %buffer = alloca [64 x i8]
    %byte = getelementptr [64 x i8], [64 x i8]* %buffer, i64 0, i64 %index
    %word = bitcast i8* %byte to i32*
    %byte_value = load i8, i8* %byte, align 1
    %word_value = load i32, i32* %word, align 1
    store i32 1, i32* %word, align 1
    %global_byte = getelementptr [64 x i8], [64 x i8]* @data, i64 0, i64 %index
    %global_word = bitcast i8* %global_byte to i32*
    %global_byte_value = load i8, i8* %global_byte, align 1
    %global_word_value = load i32, i32* %global_word, align 1
    ret void
  }
)IR";

const Instruction *instruction(const Function &function, StringRef name) {
  for (const auto &block : function)
    for (const auto &inst : block)
      if (inst.getName() == name)
        return &inst;
  return nullptr;
}

void checkUnknownOffsets(Module &module, HeapRegionOracle &oracle) {
  const auto &function = *module.getFunction("access");
  for (StringRef name :
       {"byte_value", "word_value", "global_byte_value", "global_word_value"}) {
    SCOPED_TRACE(name.str());
    const auto *load = cast<LoadInst>(instruction(function, name));
    const auto width = module.getDataLayout().getTypeStoreSize(load->getType());
    const auto access =
        oracle.resolveAccess(function, load, load->getPointerOperand(),
                             width.getFixedSize(), load->getType());
    ASSERT_EQ(access.kind, AccessResolutionKind::ExactTargets);
    ASSERT_EQ(access.targets.size(), 1u);
    EXPECT_EQ(access.targets.front().size, width.getFixedSize());
    EXPECT_LT(access.targets.front().offset, 0);
    EXPECT_TRUE(access.targets.front().isWholeObject());
    EXPECT_FALSE(access.canStrongUpdate());
    // Knowing the transfer width must not make the unknown write footprint
    // disjoint from an arbitrary known field of the same region.
    const RegionKey farCell{access.targets.front().regionId, 48, 4, false};
    EXPECT_TRUE(access.targets.front().overlaps(farCell));
  }
  const auto *word = instruction(function, "word");
  const auto unknownWidth = oracle.resolveAccess(function, word, word, 0);
  ASSERT_EQ(unknownWidth.kind, AccessResolutionKind::ExactTargets);
  ASSERT_EQ(unknownWidth.targets.size(), 1u);
  EXPECT_EQ(unknownWidth.targets.front().size, 0u);
  EXPECT_FALSE(unknownWidth.canStrongUpdate());
  for (const auto &inst : function.getEntryBlock()) {
    if (const auto *store = dyn_cast<StoreInst>(&inst)) {
      const auto access =
          oracle.resolveAccess(function, store, store->getPointerOperand(), 4,
                               store->getValueOperand()->getType());
      ASSERT_EQ(access.kind, AccessResolutionKind::ExactTargets);
      ASSERT_EQ(access.targets.size(), 1u);
      EXPECT_EQ(access.targets.front().size, 4u);
      EXPECT_TRUE(access.targets.front().isWholeObject());
      EXPECT_FALSE(access.canStrongUpdate());
    }
  }
}

TEST(PlasmaMemoryAccessWidth, FallbackPreservesWidthWithUnknownOffset) {
  LLVMContext context;
  auto module = parseModuleChecked(context, accessIR, "FallbackAccessWidths");
  HeapRegionOracle oracle(*module);
  checkUnknownOffsets(*module, oracle);
}

TEST(PlasmaMemoryAccessWidth, AliasBackendsPreserveWidthWithUnknownOffset) {
  for (const char *backend : {"seadsa", "sparrow"}) {
    SCOPED_TRACE(backend);
    LLVMContext context;
    auto module = parseModuleChecked(context, accessIR, "AliasAccessWidths");
    auto aa = createVerificationAliasAnalysis(*module, backend);
    ASSERT_NE(aa, nullptr);
    HeapRegionOracle oracle(*module, aa.get());
    checkUnknownOffsets(*module, oracle);
  }
}

TEST(PlasmaMemoryAccessWidth, KnownOffsetRetainsStrongUpdateEligibility) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    define void @access() {
      %buffer = alloca [8 x i32]
      %word = getelementptr [8 x i32], [8 x i32]* %buffer, i64 0, i64 3
      store i32 7, i32* %word
      ret void
    }
  )IR",
                                   "KnownAccessWidth");
  HeapRegionOracle oracle(*module);
  const auto &function = *module->getFunction("access");
  const auto *word = instruction(function, "word");
  const auto access = oracle.resolveAccess(function, word, word, 4);
  ASSERT_EQ(access.kind, AccessResolutionKind::ExactTargets);
  ASSERT_EQ(access.targets.size(), 1u);
  EXPECT_EQ(access.targets.front().offset, 12);
  EXPECT_EQ(access.targets.front().size, 4u);
  EXPECT_TRUE(access.canStrongUpdate());
}

} // namespace
