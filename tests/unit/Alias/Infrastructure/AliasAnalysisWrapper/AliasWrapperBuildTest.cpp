#include "Alias/InclusionBased/SparrowAA/AndersenAA.h"
#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/SourceMgr.h>
#include <gtest/gtest.h>

namespace {
class AliasWrapperBuildTest : public ::testing::Test {
protected:
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module;
  llvm::Value *first = nullptr;
  llvm::Value *second = nullptr;

  void SetUp() override {
    llvm::SMDiagnostic error;
    module = llvm::parseAssemblyString(R"(
      define void @main() {
        %a = alloca i32
        %b = alloca i32
        ret void
      }
    )", error, context);
    ASSERT_NE(module, nullptr);
    auto &block = module->getFunction("main")->getEntryBlock();
    first = &block.front();
    auto next = block.begin();
    ++next;
    second = &*next;
  }
};

TEST_F(AliasWrapperBuildTest, CoreBackendsRemainAvailable) {
  for (auto config : {lotus::AAConfig::SparrowAA_NoCtx(),
                      lotus::AAConfig::DyckAA(),
                      lotus::AAConfig::Combined(),
                      lotus::AAConfig::SeaDsa_CI(),
                      lotus::AAConfig::SeaDsa_CS()}) {
    lotus::AliasAnalysisWrapper wrapper(*module, config);
    ASSERT_TRUE(wrapper.isInitialized()) << config.getName();
    EXPECT_EQ(wrapper.query(first, first), llvm::AliasResult::MustAlias);
    EXPECT_EQ(wrapper.query(first, second), llvm::AliasResult::NoAlias);
  }
}

TEST_F(AliasWrapperBuildTest, SeaDsaSupportsFieldDisjointnessAndCallbacks) {
  llvm::SMDiagnostic error;
  auto ir = llvm::parseAssemblyString(R"(
    %struct.Pair = type { i32, i32 }
    define i32 @add(i32 %x) {
      %r = add i32 %x, 1
      ret i32 %r
    }
    define i32 @sub(i32 %x) {
      %r = sub i32 %x, 1
      ret i32 %r
    }
    define i32 @dispatch(i32 (i32)* %fp, i32 %x) {
      %r = call i32 %fp(i32 %x)
      ret i32 %r
    }
    define i32 @main() {
      %s = alloca %struct.Pair
      %f0 = getelementptr inbounds %struct.Pair, %struct.Pair* %s, i32 0, i32 0
      %f1 = getelementptr inbounds %struct.Pair, %struct.Pair* %s, i32 0, i32 1
      store i32 1, i32* %f0
      store i32 2, i32* %f1
      %r = call i32 @dispatch(i32 (i32)* @add, i32 3)
      ret i32 %r
    }
  )", error, context);
  ASSERT_NE(ir, nullptr);

  lotus::AliasAnalysisWrapper wrapper(*ir, lotus::AAConfig::SeaDsa_CS());
  ASSERT_TRUE(wrapper.isInitialized());
  ASSERT_NE(wrapper.getSeaDsaGlobalAnalysis(), nullptr);
  ASSERT_NE(wrapper.getSpecManager(), nullptr);

  llvm::Function *mainFn = ir->getFunction("main");
  llvm::Instruction *f0 = nullptr;
  llvm::Instruction *f1 = nullptr;
  for (auto &I : mainFn->getEntryBlock()) {
    if (I.getName() == "f0")
      f0 = &I;
    else if (I.getName() == "f1")
      f1 = &I;
  }
  ASSERT_NE(f0, nullptr);
  ASSERT_NE(f1, nullptr);
  EXPECT_EQ(wrapper.query(f0, f1), llvm::AliasResult::NoAlias);

  llvm::Function *dispFn = ir->getFunction("dispatch");
  llvm::CallBase *indCall = nullptr;
  for (auto &I : dispFn->getEntryBlock()) {
    if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I))
      indCall = CB;
  }
  ASSERT_NE(indCall, nullptr);
  std::vector<const llvm::Function *> targets;
  wrapper.getIndirectCallTargets(indCall, targets);
  EXPECT_EQ(targets.size(), 1u);
  EXPECT_EQ(targets.front(), ir->getFunction("add"));

  const auto fallback = lotus::AAConfig::DyckAA();
  EXPECT_EQ(lotus::parseAAConfigFromString("seadsa", fallback),
            lotus::AAConfig::SeaDsa_CS());
  EXPECT_EQ(lotus::parseAAConfigFromString("seadsa-ci", fallback),
            lotus::AAConfig::SeaDsa_CI());
}

TEST_F(AliasWrapperBuildTest, DisabledBackendsFailConservatively) {
  std::vector<lotus::AAConfig::Implementation> disabled;
#if !LOTUS_AA_WRAPPER_ENABLE_DDA
  disabled.push_back(lotus::AAConfig::Implementation::DDA);
#endif
#if !LOTUS_AA_WRAPPER_ENABLE_TPA
  disabled.push_back(lotus::AAConfig::Implementation::TPA);
#endif
#if !LOTUS_AA_WRAPPER_ENABLE_CCLYZER
  disabled.push_back(lotus::AAConfig::Implementation::CclyzerAA);
#endif
  if (disabled.empty())
    GTEST_SKIP() << "All optional wrapper backends are enabled";
  for (auto implementation : disabled) {
    lotus::AAConfig config;
    config.impl = implementation;
    lotus::AliasAnalysisWrapper wrapper(*module, config);
    EXPECT_FALSE(wrapper.isInitialized());
    // Even identical pointers must not bypass the initialization failure.
    EXPECT_EQ(wrapper.query(first, first), llvm::AliasResult::MayAlias);
    EXPECT_EQ(wrapper.query(first, second), llvm::AliasResult::MayAlias);
    std::vector<const llvm::Value *> points_to;
    EXPECT_FALSE(wrapper.getPointsToSet(first, points_to));
    EXPECT_TRUE(wrapper.mayNull(first));
  }
}

TEST_F(AliasWrapperBuildTest, EnabledOptionalBackendsInitialize) {
  std::vector<lotus::AAConfig::Implementation> enabled;
#if LOTUS_AA_WRAPPER_ENABLE_DDA
  enabled.push_back(lotus::AAConfig::Implementation::DDA);
#endif
#if LOTUS_AA_WRAPPER_ENABLE_TPA
  enabled.push_back(lotus::AAConfig::Implementation::TPA);
#endif
  if (enabled.empty())
    GTEST_SKIP() << "All optional in-process wrapper backends are disabled";
  for (auto implementation : enabled) {
    // TPA normalizes the module, so give each backend its own input.
    llvm::SMDiagnostic error;
    auto input = llvm::parseAssemblyString(R"(
      define void @main() {
        %a = alloca i32
        %b = alloca i32
        ret void
      }
    )", error, context);
    ASSERT_NE(input, nullptr);
    auto *pointer = &input->getFunction("main")->getEntryBlock().front();
    lotus::AAConfig config;
    config.impl = implementation;
    lotus::AliasAnalysisWrapper wrapper(*input, config);
    ASSERT_TRUE(wrapper.isInitialized());
    // Obtain the pointer after initialization in case normalization replaced it.
    pointer = &input->getFunction("main")->getEntryBlock().front();
    EXPECT_EQ(wrapper.query(pointer, pointer), llvm::AliasResult::MustAlias);
  }
}

TEST_F(AliasWrapperBuildTest, PrecisionPresetsMapToExpectedConfigs) {
  EXPECT_EQ(lotus::AAConfig::FICI(), lotus::AAConfig::SparrowAA_NoCtx());
  EXPECT_EQ(lotus::AAConfig::FICS(), lotus::AAConfig::SparrowAA_1CFA());
  EXPECT_EQ(lotus::AAConfig::FICS(0), lotus::AAConfig::SparrowAA_NoCtx());
  EXPECT_EQ(lotus::AAConfig::FICS(2), lotus::AAConfig::SparrowAA_2CFA());
  EXPECT_EQ(lotus::AAConfig::FSCI(), lotus::AAConfig::TPA_NoCtx());
  EXPECT_EQ(lotus::AAConfig::FSCS(), lotus::AAConfig::TPA_1CFA());
  EXPECT_EQ(lotus::AAConfig::FSCS(0), lotus::AAConfig::TPA_NoCtx());
  EXPECT_EQ(lotus::AAConfig::FSCS(2), lotus::AAConfig::TPA_2CFA());

  const auto fallback = lotus::AAConfig::DyckAA();
  EXPECT_EQ(lotus::parseAAConfigFromString("fici", fallback),
            lotus::AAConfig::FICI());
  EXPECT_EQ(lotus::parseAAConfigFromString("FICS", fallback),
            lotus::AAConfig::FICS(1));
  EXPECT_EQ(lotus::parseAAConfigFromString("fics-2cfa", fallback),
            lotus::AAConfig::FICS(2));
  EXPECT_EQ(lotus::parseAAConfigFromString("fsci", fallback),
            lotus::AAConfig::FSCI());
  EXPECT_EQ(lotus::parseAAConfigFromString("fscs", fallback),
            lotus::AAConfig::FSCS(1));
  EXPECT_EQ(lotus::parseAAConfigFromString("fscs-3", fallback),
            lotus::AAConfig::FSCS(3));
  EXPECT_EQ(lotus::parseAAConfigFromString("fics-invalid", fallback), fallback);
}

TEST_F(AliasWrapperBuildTest, SparrowAAExposesAndersenAAAndTLIAndAliases) {
  const auto fallback = lotus::AAConfig::DyckAA();
  EXPECT_EQ(lotus::parseAAConfigFromString("sparrow", fallback),
            lotus::AAConfig::SparrowAA_NoCtx());
  EXPECT_EQ(lotus::parseAAConfigFromString("sparrow-ci", fallback),
            lotus::AAConfig::SparrowAA_NoCtx());
  EXPECT_EQ(lotus::parseAAConfigFromString("sparrow-1cfa", fallback),
            lotus::AAConfig::SparrowAA_1CFA());
  EXPECT_EQ(lotus::parseAAConfigFromString("sparrow-2cfa", fallback),
            lotus::AAConfig::SparrowAA_2CFA());

  lotus::AliasAnalysisWrapper sparrowWrap(*module,
                                         lotus::AAConfig::SparrowAA_1CFA());
  ASSERT_TRUE(sparrowWrap.isInitialized());
  ASSERT_NE(sparrowWrap.getAndersenAA(), nullptr);
  EXPECT_TRUE(sparrowWrap.getAndersenAA()->isContextSensitive());
  EXPECT_NE(sparrowWrap.getTargetLibraryInfo(), nullptr);

  lotus::AliasAnalysisWrapper combinedWrap(*module,
                                          lotus::AAConfig::Combined());
  ASSERT_TRUE(combinedWrap.isInitialized());
  EXPECT_EQ(combinedWrap.getAndersenAA(), nullptr);
}
} // namespace
