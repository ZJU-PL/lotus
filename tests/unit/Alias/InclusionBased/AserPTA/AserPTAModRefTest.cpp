//
// AserPTAModRefTest.cpp - Unit tests for AserPTA ModRefAnalysis and Pass
//

#include "Alias/InclusionBased/AserPTA/PTADriver.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Context/KCallSite.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Context/NoCtx.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/ModRefAnalysis.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/LanguageModel/DefaultLangModel/DefaultLangModel.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/MemoryModel/FieldInsensitive/FIMemModel.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/MemoryModel/FieldSensitive/FSMemModel.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/PointerAnalysisPass.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/Andersen.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/DeepPropagation.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/PartialUpdateSolver.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/PointsTo/BDDPts.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/WavePropagation.h"
#include "Alias/InclusionBased/AserPTA/PreProcessing/Passes/CanonicalizeGEPPass.h"
#include "Alias/InclusionBased/AserPTA/PreProcessing/Passes/LoweringMemCpyPass.h"
#include "TestUtils/LLVMHelpers.h"

#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <gtest/gtest.h>

#include <string>

using namespace llvm;
using namespace aser;
using namespace lotus::unittest;

namespace {

using FI_NoCtx_Model = DefaultLangModel<NoCtx, FIMemModel<NoCtx>>;
using FS_NoCtx_Model = DefaultLangModel<NoCtx, FSMemModel<NoCtx>>;
using FS_1CFA_Model = DefaultLangModel<KCallSite<1>, FSMemModel<KCallSite<1>>>;
using FS_2CFA_Model = DefaultLangModel<KCallSite<2>, FSMemModel<KCallSite<2>>>;

template <typename Solver>
void preprocessAndAnalyze(llvm::Module &M, Solver &solver) {
  llvm::legacy::PassManager passes;
  passes.add(new CanonicalizeGEPPass());
  passes.add(new LoweringMemCpyPass());
  passes.run(M);
  solver.analyze(&M);
}

const CallBase *findCallTo(const Function *F, StringRef calleeName) {
  if (!F)
    return nullptr;
  for (const Instruction &I : instructions(*F)) {
    if (const auto *CB = dyn_cast<CallBase>(&I)) {
      if (const Function *callee = CB->getCalledFunction()) {
        if (callee->getName() == calleeName)
          return CB;
      }
    }
  }
  return nullptr;
}

TEST(AserPTAModRef, IntraproceduralAndCalleeModRef_FI_Wave) {
  const char *ir = R"(
    @g_mod = global i32 0
    @g_ref = global i32 42
    @g_untouched = global i32 7

    define i32 @writer_and_reader() {
      %v = load i32, i32* @g_ref
      store i32 %v, i32* @g_mod
      ret i32 %v
    }

    define i32 @reader_only() {
      %v = load i32, i32* @g_ref
      ret i32 %v
    }

    define i32 @pure_arith(i32 %a, i32 %b) {
      %s = add i32 %a, %b
      ret i32 %s
    }

    define i32 @main() {
      %r1 = call i32 @writer_and_reader()
      %r2 = call i32 @reader_only()
      %r3 = call i32 @pure_arith(i32 %r1, i32 %r2)
      ret i32 %r3
    }
  )";

  LLVMContext Ctx;
  auto M = parseModule(Ctx, ir, "modref-basic");
  ASSERT_NE(M, nullptr);

  WavePropagation<FI_NoCtx_Model> solver;
  preprocessAndAnalyze(*M, solver);
  ModRefAnalysis<WavePropagation<FI_NoCtx_Model>> mr(solver);

  const Function *writerReader = M->getFunction("writer_and_reader");
  const Function *readerOnly = M->getFunction("reader_only");
  const Function *pureFn = M->getFunction("pure_arith");
  const Function *mainFn = M->getFunction("main");
  const GlobalVariable *gMod = M->getGlobalVariable("g_mod");
  const GlobalVariable *gRef = M->getGlobalVariable("g_ref");
  const GlobalVariable *gUntouched = M->getGlobalVariable("g_untouched");

  ASSERT_TRUE(mr.hasSummary(writerReader));
  ASSERT_TRUE(mr.hasSummary(readerOnly));
  ASSERT_TRUE(mr.hasSummary(pureFn));

  EXPECT_EQ(mr.getModRefInfo(writerReader, gMod), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(writerReader, gRef), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(writerReader, gUntouched), ModRefResult::NoModRef);
  EXPECT_FALSE(mr.isReadOnly(writerReader));

  EXPECT_EQ(mr.getModRefInfo(readerOnly, gMod), ModRefResult::NoModRef);
  EXPECT_EQ(mr.getModRefInfo(readerOnly, gRef), ModRefResult::Ref);
  EXPECT_TRUE(mr.isReadOnly(readerOnly));
  EXPECT_FALSE(mr.doesNotAccessMemory(readerOnly));

  EXPECT_TRUE(mr.isReadOnly(pureFn));
  EXPECT_TRUE(mr.doesNotAccessMemory(pureFn));
  EXPECT_EQ(mr.getModRefInfo(pureFn, gMod), ModRefResult::NoModRef);

  // Interprocedural propagation into main.
  EXPECT_EQ(mr.getModRefInfo(mainFn, gMod), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(mainFn, gRef), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(mainFn, gUntouched), ModRefResult::NoModRef);

  // CallSite queries.
  const CallBase *csWR = findCallTo(mainFn, "writer_and_reader");
  const CallBase *csRO = findCallTo(mainFn, "reader_only");
  const CallBase *csPure = findCallTo(mainFn, "pure_arith");
  ASSERT_NE(csWR, nullptr);
  ASSERT_NE(csRO, nullptr);
  ASSERT_NE(csPure, nullptr);

  EXPECT_EQ(mr.getModRefInfo(csWR, gMod), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(csWR, gRef), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(csRO, gMod), ModRefResult::NoModRef);
  EXPECT_EQ(mr.getModRefInfo(csRO, gRef), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(csPure, gMod), ModRefResult::NoModRef);

  // Call vs call ModRef interference.
  EXPECT_EQ(mr.getModRefInfo(csWR, csRO), ModRefResult::NoModRef);
  EXPECT_EQ(mr.getModRefInfo(csRO, csWR), ModRefResult::NoModRef);
  EXPECT_FALSE(mr.mayInterfere(readerOnly, pureFn));
}

TEST(AserPTAModRef, FieldSensitiveStructPrecisionAndWholeBlockMemset) {
  const char *ir = R"(
    %struct.Pair = type { i32, i32 }

    declare void @llvm.memset.p0i8.i64(i8* nocapture writeonly, i8, i64, i1 immarg)
    declare void @llvm.memcpy.p0i8.p0i8.i64(i8* noalias nocapture writeonly, i8* noalias nocapture readonly, i64, i1 immarg)

    define void @write_first(%struct.Pair* %p) {
      %f0 = getelementptr inbounds %struct.Pair, %struct.Pair* %p, i32 0, i32 0
      store i32 10, i32* %f0
      ret void
    }

    define i32 @read_second(%struct.Pair* %p) {
      %f1 = getelementptr inbounds %struct.Pair, %struct.Pair* %p, i32 0, i32 1
      %v = load i32, i32* %f1
      ret i32 %v
    }

    define void @zero_all(%struct.Pair* %p) {
      %raw = bitcast %struct.Pair* %p to i8*
      call void @llvm.memset.p0i8.i64(i8* %raw, i8 0, i64 8, i1 false)
      ret void
    }

    define void @dyn_copy(%struct.Pair* %dst, %struct.Pair* %src, i64 %n) {
      %d = bitcast %struct.Pair* %dst to i8*
      %s = bitcast %struct.Pair* %src to i8*
      call void @llvm.memcpy.p0i8.p0i8.i64(i8* %d, i8* %s, i64 %n, i1 false)
      ret void
    }

    define i32 @main(i64 %n) {
      %s1 = alloca %struct.Pair
      %s2 = alloca %struct.Pair
      %s1_f0 = getelementptr inbounds %struct.Pair, %struct.Pair* %s1, i32 0, i32 0
      %s1_f1 = getelementptr inbounds %struct.Pair, %struct.Pair* %s1, i32 0, i32 1
      %s2_f1 = getelementptr inbounds %struct.Pair, %struct.Pair* %s2, i32 0, i32 1
      call void @write_first(%struct.Pair* %s1)
      %v1 = call i32 @read_second(%struct.Pair* %s1)
      call void @zero_all(%struct.Pair* %s2)
      call void @dyn_copy(%struct.Pair* %s2, %struct.Pair* %s1, i64 %n)
      ret i32 %v1
    }
  )";

  LLVMContext Ctx;
  auto M = parseModule(Ctx, ir, "modref-fs");
  ASSERT_NE(M, nullptr);

  PartialUpdateSolver<FS_NoCtx_Model> solver;
  preprocessAndAnalyze(*M, solver);
  ModRefAnalysis<PartialUpdateSolver<FS_NoCtx_Model>> mr(solver);

  const Function *mainFn = M->getFunction("main");
  const Function *writeFirst = M->getFunction("write_first");
  const Function *readSecond = M->getFunction("read_second");
  const Function *zeroAll = M->getFunction("zero_all");
  const Function *dynCopy = M->getFunction("dyn_copy");

  const Value *s1f0 = findInstructionByName(mainFn, "s1_f0");
  const Value *s1f1 = findInstructionByName(mainFn, "s1_f1");
  const Value *s2f1 = findInstructionByName(mainFn, "s2_f1");
  ASSERT_NE(s1f0, nullptr);
  ASSERT_NE(s1f1, nullptr);
  ASSERT_NE(s2f1, nullptr);

  // Field-sensitive precision: writing f0 does not touch f1!
  EXPECT_EQ(mr.getModRefInfo(writeFirst, s1f0), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(writeFirst, s1f1), ModRefResult::NoModRef);

  EXPECT_EQ(mr.getModRefInfo(readSecond, s1f0), ModRefResult::NoModRef);
  EXPECT_EQ(mr.getModRefInfo(readSecond, s1f1), ModRefResult::Ref);

  EXPECT_FALSE(mr.mayInterfere(writeFirst, readSecond));

  // Whole-block memset touches all fields of %s2 (including f1), not %s1.
  EXPECT_EQ(mr.getModRefInfo(zeroAll, s2f1), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(zeroAll, s1f0), ModRefResult::NoModRef);

  // Dynamic memcpy reads %s1 fields and modifies %s2 fields.
  EXPECT_EQ(mr.getModRefInfo(dynCopy, s1f1), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(dynCopy, s2f1), ModRefResult::Mod);

  // read_second reads %s1.f1 and dyn_copy also only reads %s1 (Mod vs Mod|Ref = NoModRef).
  const CallBase *csRead = findCallTo(mainFn, "read_second");
  const CallBase *csCopy = findCallTo(mainFn, "dyn_copy");
  const CallBase *csZero = findCallTo(mainFn, "zero_all");
  ASSERT_NE(csRead, nullptr);
  ASSERT_NE(csCopy, nullptr);
  ASSERT_NE(csZero, nullptr);
  EXPECT_EQ(mr.getModRefInfo(csRead, csCopy), ModRefResult::NoModRef);
  EXPECT_EQ(mr.getModRefInfo(csZero, csCopy), ModRefResult::Mod);
}

TEST(AserPTAModRef, ContextSensitiveDistinguishesCallSites_1CFA_And_2CFA) {
  const char *ir = R"(
    define void @write_ptr(i32* %p) {
      store i32 99, i32* %p
      ret void
    }

    define void @wrap(i32* %q) {
      call void @write_ptr(i32* %q)
      ret void
    }

    define i32 @main() {
      %a = alloca i32
      %b = alloca i32
      call void @wrap(i32* %a)
      call void @wrap(i32* %b)
      ret i32 0
    }
  )";

  // 1) 2-CFA preserves separate call-site effects through @wrap -> @write_ptr.
  {
    LLVMContext Ctx;
    auto M = parseModule(Ctx, ir, "modref-2cfa");
    ASSERT_NE(M, nullptr);

    WavePropagation<FS_2CFA_Model> solver;
    preprocessAndAnalyze(*M, solver);
    ModRefAnalysis<WavePropagation<FS_2CFA_Model>> mr(solver);

    const Function *mainFn = M->getFunction("main");
    const Function *wrapFn = M->getFunction("wrap");
    const Value *a = findInstructionByName(mainFn, "a");
    const Value *b = findInstructionByName(mainFn, "b");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);

    std::vector<const CallBase *> calls;
    for (const Instruction &I : instructions(*mainFn)) {
      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        if (CB->getCalledFunction() == wrapFn)
          calls.push_back(CB);
      }
    }
    ASSERT_EQ(calls.size(), 2u);

    EXPECT_EQ(mr.getModRefInfo(calls[0], a), ModRefResult::Mod);
    EXPECT_EQ(mr.getModRefInfo(calls[0], b), ModRefResult::NoModRef);

    EXPECT_EQ(mr.getModRefInfo(calls[1], a), ModRefResult::NoModRef);
    EXPECT_EQ(mr.getModRefInfo(calls[1], b), ModRefResult::Mod);

    EXPECT_EQ(mr.getModRefInfo(calls[0], calls[1]), ModRefResult::NoModRef);

    // Function summary of wrap aggregates both call sites.
    EXPECT_EQ(mr.getModRefInfo(wrapFn, a), ModRefResult::Mod);
    EXPECT_EQ(mr.getModRefInfo(wrapFn, b), ModRefResult::Mod);
  }

  // 2) 0-CFA conflates @write_ptr across contexts.
  {
    LLVMContext Ctx;
    auto M = parseModule(Ctx, ir, "modref-0cfa");
    ASSERT_NE(M, nullptr);

    WavePropagation<FS_NoCtx_Model> solver;
    preprocessAndAnalyze(*M, solver);
    ModRefAnalysis<WavePropagation<FS_NoCtx_Model>> mr(solver);

    const Function *mainFn = M->getFunction("main");
    const Function *wrapFn = M->getFunction("wrap");
    const Value *b = findInstructionByName(mainFn, "b");
    std::vector<const CallBase *> calls;
    for (const Instruction &I : instructions(*mainFn)) {
      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        if (CB->getCalledFunction() == wrapFn)
          calls.push_back(CB);
      }
    }
    ASSERT_EQ(calls.size(), 2u);
    EXPECT_EQ(mr.getModRefInfo(calls[0], b), ModRefResult::Mod);
  }
}

TEST(AserPTAModRef, MutualRecursionAndIndirectCalls) {
  const char *ir = R"(
    @g_write = global i32 0
    @g_read = global i32 5
    @g_other = global i32 9

    define void @indirect_writer() {
      store i32 1, i32* @g_write
      ret void
    }

    define i32 @indirect_reader() {
      %v = load i32, i32* @g_read
      ret i32 %v
    }

    define void @ping(i1 %cond) {
      store i32 2, i32* @g_write
      br i1 %cond, label %rec, label %done
    rec:
      call void @pong(i1 false)
      ret void
    done:
      ret void
    }

    define void @pong(i1 %cond) {
      %v = load i32, i32* @g_read
      br i1 %cond, label %rec, label %done
    rec:
      call void @ping(i1 false)
      ret void
    done:
      ret void
    }

    define i32 @main(i1 %pick) {
      %fp = select i1 %pick, void ()* @indirect_writer, void ()* @indirect_writer
      %cs_ind = call void ()* () null
      call void %fp()
      call void @ping(i1 true)
      ret i32 0
    }
  )";
  // Build clean IR without invalid call syntax.
  const char *cleanIR = R"(
    @g_write = global i32 0
    @g_read = global i32 5
    @g_other = global i32 9

    define void @indirect_writer() {
      store i32 1, i32* @g_write
      ret void
    }

    define i32 @indirect_reader() {
      %v = load i32, i32* @g_read
      ret i32 %v
    }

    define void @ping(i1 %cond) {
      store i32 2, i32* @g_write
      br i1 %cond, label %rec, label %done
    rec:
      call void @pong(i1 false)
      ret void
    done:
      ret void
    }

    define void @pong(i1 %cond) {
      %v = load i32, i32* @g_read
      br i1 %cond, label %rec, label %done
    rec:
      call void @ping(i1 false)
      ret void
    }

    define void @run_indirect(i1 %pick) {
      %fp = select i1 %pick, void ()* @indirect_writer, void ()* @indirect_writer
      call void %fp()
      ret void
    }

    define i32 @main(i1 %cond) {
      call void @run_indirect(i1 %cond)
      call void @ping(i1 true)
      %x = call i32 @indirect_reader()
      ret i32 %x
    }
  )";
  (void)ir;

  LLVMContext Ctx;
  auto M = parseModule(Ctx, cleanIR, "modref-scc-ind");
  ASSERT_NE(M, nullptr);

  DeepPropagation<FS_NoCtx_Model> solver;
  preprocessAndAnalyze(*M, solver);
  ModRefAnalysis<DeepPropagation<FS_NoCtx_Model>> mr(solver);

  const Function *ping = M->getFunction("ping");
  const Function *pong = M->getFunction("pong");
  const Function *runInd = M->getFunction("run_indirect");
  const Function *indReader = M->getFunction("indirect_reader");
  const GlobalVariable *gWrite = M->getGlobalVariable("g_write");
  const GlobalVariable *gRead = M->getGlobalVariable("g_read");
  const GlobalVariable *gOther = M->getGlobalVariable("g_other");

  // Mutual recursion SCC propagates both @g_write (Mod) and @g_read (Ref) to ping & pong.
  EXPECT_EQ(mr.getModRefInfo(ping, gWrite), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(ping, gRead), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(ping, gOther), ModRefResult::NoModRef);

  EXPECT_EQ(mr.getModRefInfo(pong, gWrite), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(pong, gRead), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(pong, gOther), ModRefResult::NoModRef);

  // Indirect call resolves to @indirect_writer only.
  EXPECT_EQ(mr.getModRefInfo(runInd, gWrite), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(runInd, gRead), ModRefResult::NoModRef);
  EXPECT_FALSE(mr.getFunctionSummary(runInd).touchesUniversal());

  // indirect_reader only reads @g_read and does not interfere with run_indirect.
  EXPECT_FALSE(mr.mayInterfere(runInd, indReader));
}

TEST(AserPTAModRef, ExternalCallsCustomSpecAndAttributes) {
  const char *ir = R"(
    @buf_mod = global [16 x i8] zeroinitializer
    @buf_ref = global [16 x i8] zeroinitializer
    @g_untouched = global i32 0

    declare i64 @strlen(i8* nocapture)
    declare i8* @strcpy(i8*, i8*)
    declare void @custom_ext(i8*, i8*, ...)
    declare i32 @pure_ext(i32*) #0
    declare i32 @readonly_ext(i32*) #1
    declare void @opaque_unknown(i8*)
    declare void @llvm.dbg.value(metadata, metadata, metadata)

    define void @call_strlen() {
      %p = getelementptr inbounds [16 x i8], [16 x i8]* @buf_ref, i64 0, i64 0
      %len = call i64 @strlen(i8* %p)
      ret void
    }

    define void @call_strcpy() {
      %d = getelementptr inbounds [16 x i8], [16 x i8]* @buf_mod, i64 0, i64 0
      %s = getelementptr inbounds [16 x i8], [16 x i8]* @buf_ref, i64 0, i64 0
      %r = call i8* @strcpy(i8* %d, i8* %s)
      ret void
    }

    define void @call_custom() {
      %d = getelementptr inbounds [16 x i8], [16 x i8]* @buf_mod, i64 0, i64 0
      %s = getelementptr inbounds [16 x i8], [16 x i8]* @buf_ref, i64 0, i64 0
      call void (i8*, i8*, ...) @custom_ext(i8* %s, i8* %d, i32 1)
      ret void
    }

    define i32 @call_attrs() {
      %r1 = call i32 @pure_ext(i32* @g_untouched)
      %r2 = call i32 @readonly_ext(i32* @g_untouched)
      ret i32 %r2
    }

    define void @call_unknown() {
      %p = getelementptr inbounds [16 x i8], [16 x i8]* @buf_mod, i64 0, i64 0
      call void @opaque_unknown(i8* %p)
      ret void
    }

    define i32 @main() {
      call void @llvm.dbg.value(metadata i32 0, metadata !{}, metadata !{})
      call void @call_strlen()
      call void @call_strcpy()
      call void @call_custom()
      %v = call i32 @call_attrs()
      call void @call_unknown()
      ret i32 %v
    }

    attributes #0 = { readnone }
    attributes #1 = { readonly }
  )";

  // Use clean IR without empty !{} metadata reference.
  const char *cleanIR = R"(
    @buf_mod = global [16 x i8] zeroinitializer
    @buf_ref = global [16 x i8] zeroinitializer
    @g_untouched = global i32 0

    declare i64 @strlen(i8* nocapture)
    declare i8* @strcpy(i8*, i8*)
    declare void @custom_ext(i8*, i8*, ...)
    declare i32 @pure_ext(i32*) #0
    declare i32 @readonly_ext(i32*) #1
    declare void @opaque_unknown(i8*)

    define void @call_strlen() {
      %p = getelementptr inbounds [16 x i8], [16 x i8]* @buf_ref, i64 0, i64 0
      %len = call i64 @strlen(i8* %p)
      ret void
    }

    define void @call_strcpy() {
      %d = getelementptr inbounds [16 x i8], [16 x i8]* @buf_mod, i64 0, i64 0
      %s = getelementptr inbounds [16 x i8], [16 x i8]* @buf_ref, i64 0, i64 0
      %r = call i8* @strcpy(i8* %d, i8* %s)
      ret void
    }

    define void @call_custom() {
      %d = getelementptr inbounds [16 x i8], [16 x i8]* @buf_mod, i64 0, i64 0
      %s = getelementptr inbounds [16 x i8], [16 x i8]* @buf_ref, i64 0, i64 0
      call void (i8*, i8*, ...) @custom_ext(i8* %s, i8* %d, i32 1)
      ret void
    }

    define i32 @call_attrs() {
      %r1 = call i32 @pure_ext(i32* @g_untouched)
      %r2 = call i32 @readonly_ext(i32* @g_untouched)
      ret i32 %r2
    }

    define void @call_unknown() {
      %p = getelementptr inbounds [16 x i8], [16 x i8]* @buf_mod, i64 0, i64 0
      call void @opaque_unknown(i8* %p)
      ret void
    }

    define i32 @main() {
      call void @call_strlen()
      call void @call_strcpy()
      call void @call_custom()
      %v = call i32 @call_attrs()
      call void @call_unknown()
      ret i32 %v
    }

    attributes #0 = { readnone }
    attributes #1 = { readonly }
  )";
  (void)ir;

  LLVMContext Ctx;
  auto M = parseModule(Ctx, cleanIR, "modref-ext");
  ASSERT_NE(M, nullptr);

  lotus::alias::AliasSpecManager specMgr(std::vector<std::string>{});
  lotus::FunctionSpec customSpec;
  customSpec.functionName = "custom_ext";
  customSpec.modref.push_back(
      {lotus::SpecOpKind::Ref,
       lotus::ValueSelector{lotus::SelectorKind::Arg, 0, true},
       lotus::QualifierKind::Data});
  customSpec.modref.push_back(
      {lotus::SpecOpKind::Mod,
       lotus::ValueSelector{lotus::SelectorKind::AfterArg, 1, true},
       lotus::QualifierKind::Region});
  specMgr.addCustomSpec("custom_ext", customSpec);
  specMgr.initialize(*M);

  WavePropagation<FS_1CFA_Model> solver;
  preprocessAndAnalyze(*M, solver);
  ModRefAnalysis<WavePropagation<FS_1CFA_Model>> mr(solver, &specMgr);

  const GlobalVariable *bufMod = M->getGlobalVariable("buf_mod");
  const GlobalVariable *bufRef = M->getGlobalVariable("buf_ref");
  const GlobalVariable *gUntouched = M->getGlobalVariable("g_untouched");

  const Function *callStrlen = M->getFunction("call_strlen");
  const Function *callStrcpy = M->getFunction("call_strcpy");
  const Function *callCustom = M->getFunction("call_custom");
  const Function *callAttrs = M->getFunction("call_attrs");
  const Function *callUnknown = M->getFunction("call_unknown");

  EXPECT_EQ(mr.getModRefInfo(callStrlen, bufRef), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(callStrlen, bufMod), ModRefResult::NoModRef);
  EXPECT_TRUE(mr.isReadOnly(callStrlen));

  EXPECT_EQ(mr.getModRefInfo(callStrcpy, bufMod), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(callStrcpy, bufRef), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(callStrcpy, gUntouched), ModRefResult::NoModRef);

  EXPECT_EQ(mr.getModRefInfo(callCustom, bufMod), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(callCustom, bufRef), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(callCustom, gUntouched), ModRefResult::NoModRef);

  EXPECT_EQ(mr.getModRefInfo(callAttrs, gUntouched), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(callAttrs, bufMod), ModRefResult::NoModRef);
  EXPECT_TRUE(mr.isReadOnly(callAttrs));

  EXPECT_TRUE(mr.getFunctionSummary(callUnknown).touchesUniversal());
  EXPECT_EQ(mr.getModRefInfo(callUnknown, gUntouched), ModRefResult::ModRef);
}

TEST(AserPTAModRef, UnresolvedIndirectCallAndIntToPtrAreConservative) {
  const char *ir = R"(
    @g = global i32 10

    define void @bad_indirect(void ()* %unknown_fp) {
      call void %unknown_fp()
      ret void
    }

    define void @inttoptr_write(i64 %addr) {
      %p = inttoptr i64 %addr to i32*
      store i32 42, i32* %p
      ret void
    }

    define i32 @main(void ()* %fp, i64 %addr) {
      call void @bad_indirect(void ()* %fp)
      call void @inttoptr_write(i64 %addr)
      ret i32 0
    }
  )";

  LLVMContext Ctx;
  auto M = parseModule(Ctx, ir, "modref-uni");
  ASSERT_NE(M, nullptr);

  PartialUpdateSolver<FS_NoCtx_Model> solver;
  preprocessAndAnalyze(*M, solver);
  ModRefAnalysis<PartialUpdateSolver<FS_NoCtx_Model>> mr(solver);

  const Function *badInd = M->getFunction("bad_indirect");
  const Function *intToPtrFn = M->getFunction("inttoptr_write");
  const GlobalVariable *g = M->getGlobalVariable("g");

  EXPECT_TRUE(mr.getFunctionSummary(badInd).touchesUniversal());
  EXPECT_EQ(mr.getModRefInfo(badInd, g), ModRefResult::ModRef);

  EXPECT_TRUE(mr.getFunctionSummary(intToPtrFn).modUniversal);
  EXPECT_EQ(mr.getModRefInfo(intToPtrFn, g), ModRefResult::Mod);
}

TEST(AserPTAModRef, ConstantExprGepFallbackWithoutCanonicalizePass) {
  const char *ir = R"(
    %struct.Pair = type { i32, i32 }
    @pair = global %struct.Pair zeroinitializer

    define void @write_second_const() {
      store i32 5, i32* getelementptr inbounds (%struct.Pair, %struct.Pair* @pair, i64 0, i32 1)
      ret void
    }

    define i32 @read_first_const() {
      %v = load i32, i32* getelementptr inbounds (%struct.Pair, %struct.Pair* @pair, i64 0, i32 0)
      ret i32 %v
    }

    define i32 @main() {
      %f0 = getelementptr inbounds %struct.Pair, %struct.Pair* @pair, i64 0, i32 0
      %f1 = getelementptr inbounds %struct.Pair, %struct.Pair* @pair, i64 0, i32 1
      call void @write_second_const()
      %v = call i32 @read_first_const()
      ret i32 %v
    }
  )";

  LLVMContext Ctx;
  auto M = parseModule(Ctx, ir, "modref-constexpr-fallback");
  ASSERT_NE(M, nullptr);

  // Deliberately run solver.analyze directly without CanonicalizeGEPPass.
  WavePropagation<FS_NoCtx_Model> solver;
  solver.analyze(M.get());
  ModRefAnalysis<WavePropagation<FS_NoCtx_Model>> mr(solver);

  const Function *mainFn = M->getFunction("main");
  const Function *writeSecond = M->getFunction("write_second_const");
  const Function *readFirst = M->getFunction("read_first_const");
  const Value *f0 = findInstructionByName(mainFn, "f0");
  const Value *f1 = findInstructionByName(mainFn, "f1");

  EXPECT_EQ(mr.getModRefInfo(writeSecond, f1), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(writeSecond, f0), ModRefResult::NoModRef);
  EXPECT_EQ(mr.getModRefInfo(readFirst, f0), ModRefResult::Ref);
  EXPECT_EQ(mr.getModRefInfo(readFirst, f1), ModRefResult::NoModRef);
  EXPECT_FALSE(mr.mayInterfere(writeSecond, readFirst));
}

TEST(AserPTAModRef, LegacyPassManagerAndAndersenAtomics) {
  const char *ir = R"(
    @counter = global i32 0
    @other = global i32 1

    define i32 @bump() {
      %old = atomicrmw add i32* @counter, i32 1 seq_cst
      ret i32 %old
    }

    define i32 @main() {
      %v = call i32 @bump()
      ret i32 %v
    }
  )";

  LLVMContext Ctx;
  auto M = parseModule(Ctx, ir, "modref-pass");
  ASSERT_NE(M, nullptr);

  llvm::legacy::PassManager passes;
  passes.add(new CanonicalizeGEPPass());
  passes.add(new PointerAnalysisPass<aser::Andersen<FS_NoCtx_Model>>());
  auto *modRefPass = new ModRefAnalysisPass<aser::Andersen<FS_NoCtx_Model>>();
  passes.add(modRefPass);
  passes.run(*M);

  const auto &mr = modRefPass->getModRef();
  const Function *bump = M->getFunction("bump");
  const GlobalVariable *counter = M->getGlobalVariable("counter");
  const GlobalVariable *other = M->getGlobalVariable("other");

  EXPECT_EQ(mr.getModRefInfo(bump, counter), ModRefResult::ModRef);
  EXPECT_EQ(mr.getModRefInfo(bump, other), ModRefResult::NoModRef);
}

TEST(AserPTAModRef, BDDPointsToBackendCompatibility) {
  const char *ir = R"(
    @x = global i32 0
    @y = global i32 0

    define void @set_x(i32* %p) {
      store i32 1, i32* %p
      ret void
    }

    define i32 @main() {
      call void @set_x(i32* @x)
      ret i32 0
    }
  )";

  LLVMContext Ctx;
  auto M = parseModule(Ctx, ir, "modref-bdd");
  ASSERT_NE(M, nullptr);

  using FS_BDD_Model = DefaultLangModel<NoCtx, FSMemModel<NoCtx>, BDDPts>;
  WavePropagation<FS_BDD_Model> solver;
  preprocessAndAnalyze(*M, solver);
  ModRefAnalysis<WavePropagation<FS_BDD_Model>> mr(solver);

  const Function *setX = M->getFunction("set_x");
  EXPECT_EQ(mr.getModRefInfo(setX, M->getGlobalVariable("x")), ModRefResult::Mod);
  EXPECT_EQ(mr.getModRefInfo(setX, M->getGlobalVariable("y")),
            ModRefResult::NoModRef);
}

} // namespace
