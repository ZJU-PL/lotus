#include "ConcurrencyCheckerTestSupport.h"

#include "Checker/Concurrency/AtomicityChecker.h"
#include "Checker/Concurrency/ConditionVariableChecker.h"
#include "Checker/Concurrency/DataRaceChecker.h"
#include "Checker/Concurrency/DeadlockChecker.h"
#include "Checker/Concurrency/LockMismatchChecker.h"
#include "Checker/Concurrency/OpenMPChecker.h"
#include "Checker/Concurrency/StarvationChecker.h"
#include "Concurrency/Core/ConcurrencyContext.h"
#include "Concurrency/LockSet/LockSetAnalysis.h"
#include "Concurrency/MHP/MHPAnalysis.h"
#include "Concurrency/Thread/Sharing/EscapeAnalysis.h"

using namespace llvm;

TEST_F(ConcurrencyCheckerTest,
       DataRaceCheckerWithoutAliasAnalysisCatchesUnknownPointerRaces) {
  const char *source = R"(
    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)

    define i8* @worker1(i8* %arg) {
    entry:
      %p1 = bitcast i8* %arg to i32*
      store i32 1, i32* %p1, align 4
      ret i8* null
    }

    define i8* @worker2(i8* %arg) {
    entry:
      %p2 = bitcast i8* %arg to i32*
      store i32 2, i32* %p2, align 4
      ret i8* null
    }

    define i32 @main(i8* %shared_buf) {
    entry:
      %t1 = alloca i8, align 1
      %t2 = alloca i8, align 1
      call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @worker1, i8* %shared_buf)
      call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @worker2, i8* %shared_buf)
      ret i32 0
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  mhp::MHPAnalysis mhp(*module);
  mhp.enableLockSetAnalysis();
  mhp.analyze();
  lotus::EscapeAnalysis escape(*module);
  escape.analyze();

  // Pass nullptr aliasAnalysis: distinct pointer arguments must still be
  // compared via the unknown-alias fallback rather than dropped across buckets.
  concurrency::DataRaceChecker checker(*module, &mhp, mhp.getLockSetAnalysis(),
                                       &escape, nullptr, nullptr, nullptr,
                                       nullptr);
  auto reports = checker.checkDataRaces();
  EXPECT_FALSE(reports.empty());
}

TEST_F(ConcurrencyCheckerTest,
       DataRaceCheckerDetectsNonAtomicAccessOnAtomicStructAndLibcMemcpy) {
  const char *source = R"(
    %struct.atomic = type { i32 }
    @atom_obj = global %struct.atomic zeroinitializer, align 4
    @dst_buf = global [8 x i8] zeroinitializer, align 1
    @src_buf = global [8 x i8] zeroinitializer, align 1

    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
    declare i8* @memcpy(i8*, i8*, i64)

    define i8* @worker1(i8* %arg) {
    entry:
      %f = getelementptr inbounds %struct.atomic, %struct.atomic* @atom_obj, i32 0, i32 0
      store i32 1, i32* %f, align 4
      %d = getelementptr [8 x i8], [8 x i8]* @dst_buf, i64 0, i64 0
      %s = getelementptr [8 x i8], [8 x i8]* @src_buf, i64 0, i64 0
      %r = call i8* @memcpy(i8* %d, i8* %s, i64 8)
      ret i8* null
    }

    define i8* @worker2(i8* %arg) {
    entry:
      %f = getelementptr inbounds %struct.atomic, %struct.atomic* @atom_obj, i32 0, i32 0
      store atomic i32 2, i32* %f monotonic, align 4
      %s = getelementptr [8 x i8], [8 x i8]* @src_buf, i64 0, i64 0
      store i8 42, i8* %s, align 1
      ret i8* null
    }

    define i32 @main() {
    entry:
      %t1 = alloca i8, align 1
      %t2 = alloca i8, align 1
      call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @worker1, i8* null)
      call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @worker2, i8* null)
      ret i32 0
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  concurrency::ConcurrencyChecker checker(*module);
  checker.enableDeadlockCheck(false);
  checker.enableAtomicityCheck(false);
  checker.enableCondVarCheck(false);
  checker.enableLockMismatchCheck(false);
  checker.enableOpenMPCheck(false);
  checker.enableMPICheck(false);
  checker.enableCUDACheck(false);
  checker.enableLinuxKernelCheck(false);
  checker.enableStarvationCheck(false);
  checker.runAnalyses();
  checker.checkDataRaces();
  // One mixed atomic/non-atomic race on @atom_obj + one libc memcpy race on
  // @src_buf.
  EXPECT_GE(checker.getStatistics().dataRacesFound, 2u);
}

TEST_F(ConcurrencyCheckerTest,
       DeadlockCheckerDetectsSharedReadGateLockAndMixedRWLockCycle) {
  // 1. Shared read-lock on @gate does NOT serialize threads and MUST NOT hide
  //    an inner AB-BA mutex deadlock.
  {
    const char *sharedGateSource = R"(
      @gate = global i8 0
      @a = global i8 0
      @b = global i8 0
      declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
      declare i32 @pthread_rwlock_rdlock(i8*)
      declare i32 @pthread_rwlock_unlock(i8*)
      declare i32 @pthread_mutex_lock(i8*)
      declare i32 @pthread_mutex_unlock(i8*)

      define i8* @w1(i8* %arg) {
      entry:
        call i32 @pthread_rwlock_rdlock(i8* @gate)
        call i32 @pthread_mutex_lock(i8* @a)
        call i32 @pthread_mutex_lock(i8* @b)
        call i32 @pthread_mutex_unlock(i8* @b)
        call i32 @pthread_mutex_unlock(i8* @a)
        call i32 @pthread_rwlock_unlock(i8* @gate)
        ret i8* null
      }

      define i8* @w2(i8* %arg) {
      entry:
        call i32 @pthread_rwlock_rdlock(i8* @gate)
        call i32 @pthread_mutex_lock(i8* @b)
        call i32 @pthread_mutex_lock(i8* @a)
        call i32 @pthread_mutex_unlock(i8* @a)
        call i32 @pthread_mutex_unlock(i8* @b)
        call i32 @pthread_rwlock_unlock(i8* @gate)
        ret i8* null
      }

      define i32 @main() {
      entry:
        %t1 = alloca i8
        %t2 = alloca i8
        call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @w1, i8* null)
        call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @w2, i8* null)
        ret i32 0
      }
    )";
    auto mod = parseModule(sharedGateSource);
    ASSERT_NE(mod, nullptr);
    concurrency::ConcurrencyChecker checker(*mod);
    checker.enableDataRaceCheck(false);
    checker.enableAtomicityCheck(false);
    checker.enableCondVarCheck(false);
    checker.enableLockMismatchCheck(false);
    checker.enableOpenMPCheck(false);
    checker.enableMPICheck(false);
    checker.enableCUDACheck(false);
    checker.enableLinuxKernelCheck(false);
    checker.enableStarvationCheck(false);
    checker.runAnalyses();
    checker.checkDeadlocks();
    EXPECT_GE(checker.getStatistics().deadlocksFound, 1u);
  }

  // 2. Mixed rwlock cycle: T1 holds rdlock(rw1)->rdlock(rw2) while T2 holds
  //    wrlock(rw2)->wrlock(rw1) IS a real deadlock and MUST be detected.
  {
    const char *mixedRWSource = R"(
      @rw1 = global i8 0
      @rw2 = global i8 0
      declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
      declare i32 @pthread_rwlock_rdlock(i8*)
      declare i32 @pthread_rwlock_wrlock(i8*)
      declare i32 @pthread_rwlock_unlock(i8*)

      define i8* @reader_pair(i8* %arg) {
      entry:
        call i32 @pthread_rwlock_rdlock(i8* @rw1)
        call i32 @pthread_rwlock_rdlock(i8* @rw2)
        call i32 @pthread_rwlock_unlock(i8* @rw2)
        call i32 @pthread_rwlock_unlock(i8* @rw1)
        ret i8* null
      }

      define i8* @writer_pair(i8* %arg) {
      entry:
        call i32 @pthread_rwlock_wrlock(i8* @rw2)
        call i32 @pthread_rwlock_wrlock(i8* @rw1)
        call i32 @pthread_rwlock_unlock(i8* @rw1)
        call i32 @pthread_rwlock_unlock(i8* @rw2)
        ret i8* null
      }

      define i32 @main() {
      entry:
        %t1 = alloca i8
        %t2 = alloca i8
        call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @reader_pair, i8* null)
        call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @writer_pair, i8* null)
        ret i32 0
      }
    )";
    auto mod = parseModule(mixedRWSource);
    ASSERT_NE(mod, nullptr);
    concurrency::ConcurrencyChecker checker(*mod);
    checker.enableDataRaceCheck(false);
    checker.enableAtomicityCheck(false);
    checker.enableCondVarCheck(false);
    checker.enableLockMismatchCheck(false);
    checker.enableOpenMPCheck(false);
    checker.enableMPICheck(false);
    checker.enableCUDACheck(false);
    checker.enableLinuxKernelCheck(false);
    checker.enableStarvationCheck(false);
    checker.runAnalyses();
    checker.checkDeadlocks();
    EXPECT_GE(checker.getStatistics().deadlocksFound, 1u);
  }

  // 3. Pure shared-read cycle (both threads only rdlock rw1 and rw2) MUST NOT
  //    be falsely reported as a deadlock.
  {
    const char *pureReadSource = R"(
      @rw1 = global i8 0
      @rw2 = global i8 0
      declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
      declare i32 @pthread_rwlock_rdlock(i8*)
      declare i32 @pthread_rwlock_unlock(i8*)

      define i8* @r1(i8* %arg) {
      entry:
        call i32 @pthread_rwlock_rdlock(i8* @rw1)
        call i32 @pthread_rwlock_rdlock(i8* @rw2)
        call i32 @pthread_rwlock_unlock(i8* @rw2)
        call i32 @pthread_rwlock_unlock(i8* @rw1)
        ret i8* null
      }

      define i8* @r2(i8* %arg) {
      entry:
        call i32 @pthread_rwlock_rdlock(i8* @rw2)
        call i32 @pthread_rwlock_rdlock(i8* @rw1)
        call i32 @pthread_rwlock_unlock(i8* @rw1)
        call i32 @pthread_rwlock_unlock(i8* @rw2)
        ret i8* null
      }

      define i32 @main() {
      entry:
        %t1 = alloca i8
        %t2 = alloca i8
        call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @r1, i8* null)
        call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @r2, i8* null)
        ret i32 0
      }
    )";
    auto mod = parseModule(pureReadSource);
    ASSERT_NE(mod, nullptr);
    concurrency::ConcurrencyChecker checker(*mod);
    checker.enableDataRaceCheck(false);
    checker.enableAtomicityCheck(false);
    checker.enableCondVarCheck(false);
    checker.enableLockMismatchCheck(false);
    checker.enableOpenMPCheck(false);
    checker.enableMPICheck(false);
    checker.enableCUDACheck(false);
    checker.enableLinuxKernelCheck(false);
    checker.enableStarvationCheck(false);
    checker.runAnalyses();
    checker.checkDeadlocks();
    EXPECT_EQ(checker.getStatistics().deadlocksFound, 0u);
  }
}

TEST_F(ConcurrencyCheckerTest,
       AtomicityCheckerDetectsUnlockedInterleaverVolatileStoreAndAtomicStruct) {
  // 1. Thread 1 holds @mtx continuously around load + volatile store, while
  //    Thread 2 writes @balance WITHOUT holding @mtx -> atomicity violation!
  {
    const char *source = R"(
      @mtx = global i8 0
      @balance = global i32 0, align 4
      declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
      declare i32 @pthread_mutex_lock(i8*)
      declare i32 @pthread_mutex_unlock(i8*)

      define i8* @locked_updater(i8* %arg) {
      entry:
        call i32 @pthread_mutex_lock(i8* @mtx)
        %v = load i32, i32* @balance, align 4
        %next = add i32 %v, 1
        store volatile i32 %next, i32* @balance, align 4
        call i32 @pthread_mutex_unlock(i8* @mtx)
        ret i8* null
      }

      define i8* @unlocked_clobber(i8* %arg) {
      entry:
        store volatile i32 99, i32* @balance, align 4
        ret i8* null
      }

      define i32 @main() {
      entry:
        %t1 = alloca i8
        %t2 = alloca i8
        call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @locked_updater, i8* null)
        call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @unlocked_clobber, i8* null)
        ret i32 0
      }
    )";
    auto mod = parseModule(source);
    ASSERT_NE(mod, nullptr);
    concurrency::ConcurrencyChecker checker(*mod);
    checker.enableDataRaceCheck(false);
    checker.enableDeadlockCheck(false);
    checker.enableCondVarCheck(false);
    checker.enableLockMismatchCheck(false);
    checker.enableOpenMPCheck(false);
    checker.enableMPICheck(false);
    checker.enableCUDACheck(false);
    checker.enableLinuxKernelCheck(false);
    checker.enableStarvationCheck(false);
    checker.enableAtomicityCheck(true);
    checker.runAnalyses();
    checker.checkAtomicityViolations();
    EXPECT_GT(checker.getStatistics().atomicityViolationsFound, 0u);
  }

  // 2. Non-atomic check-then-act composed of two separate atomic ops on a
  //    %struct.atomic MUST be detected as an atomicity violation.
  {
    const char *atomicStructSource = R"(
      %struct.atomic = type { i32 }
      @counter = global %struct.atomic zeroinitializer, align 4
      declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)

      define i8* @inc_atomic_split(i8* %arg) {
      entry:
        %p = getelementptr inbounds %struct.atomic, %struct.atomic* @counter, i32 0, i32 0
        %v = load atomic i32, i32* %p seq_cst, align 4
        %n = add i32 %v, 1
        store atomic i32 %n, i32* %p seq_cst, align 4
        ret i8* null
      }

      define i8* @clobber_atomic(i8* %arg) {
      entry:
        %p = getelementptr inbounds %struct.atomic, %struct.atomic* @counter, i32 0, i32 0
        store atomic i32 0, i32* %p seq_cst, align 4
        ret i8* null
      }

      define i32 @main() {
      entry:
        %t1 = alloca i8
        %t2 = alloca i8
        call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @inc_atomic_split, i8* null)
        call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @clobber_atomic, i8* null)
        ret i32 0
      }
    )";
    auto mod = parseModule(atomicStructSource);
    ASSERT_NE(mod, nullptr);
    concurrency::ConcurrencyChecker checker(*mod);
    checker.enableDataRaceCheck(false);
    checker.enableDeadlockCheck(false);
    checker.enableCondVarCheck(false);
    checker.enableLockMismatchCheck(false);
    checker.enableOpenMPCheck(false);
    checker.enableMPICheck(false);
    checker.enableCUDACheck(false);
    checker.enableLinuxKernelCheck(false);
    checker.enableStarvationCheck(false);
    checker.enableAtomicityCheck(true);
    checker.runAnalyses();
    checker.checkAtomicityViolations();
    EXPECT_GT(checker.getStatistics().atomicityViolationsFound, 0u);
  }
}

TEST_F(ConcurrencyCheckerTest,
       OpenMPCheckerPropagatesPastEntryBlockAndDetectsNestedSpinLoop) {
  const char *source = R"(
    @flag = global i32 0, align 4
    declare i32 @__kmpc_omp_task(i8*, i32, i8*)
    declare void @__kmpc_for_static_fini(i8*, i32)
    declare void @__kmpc_for_static_init_4(i8*, i32, i32*, i32*, i32*, i32*, i32, i32)

    define void @task_in_non_entry(i1 %cond) {
    entry:
      br i1 %cond, label %spawn_bb, label %exit_bb
    spawn_bb:
      %t = call i32 @__kmpc_omp_task(i8* null, i32 0, i8* null)
      br label %exit_bb
    exit_bb:
      ret void
    }

    define void @nowait_in_non_entry(i1 %cond) {
    entry:
      %last = alloca i32
      %lower = alloca i32
      %upper = alloca i32
      %stride = alloca i32
      br i1 %cond, label %work, label %done
    work:
      call void @__kmpc_for_static_fini(i8* null, i32 0)
      call void @__kmpc_for_static_init_4(i8* null, i32 0, i32* %last,
                                          i32* %lower, i32* %upper,
                                          i32* %stride, i32 1, i32 1)
      br label %done
    done:
      ret void
    }

    define void @.omp_outlined.nested(i32 %n) {
    entry:
      br label %outer
    outer:
      %i = phi i32 [ 0, %entry ], [ %next, %outer_latch ]
      br label %inner_spin
    inner_spin:
      %v = load i32, i32* @flag, align 4
      %waiting = icmp eq i32 %v, 0
      br i1 %waiting, label %inner_spin, label %outer_latch
    outer_latch:
      %next = add i32 %i, 1
      %more = icmp slt i32 %next, %n
      br i1 %more, label %outer, label %exit
    exit:
      ret void
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  concurrency::OpenMPChecker checker(*module, nullptr,
                                     ThreadAPI::getThreadAPI());
  auto reports = checker.checkOpenMPBugs();

  bool foundTaskwait = false;
  bool foundNowait = false;
  bool foundMissingFlush = false;
  for (const auto &r : reports) {
    if (r.bugType == concurrency::ConcurrencyBugType::OMP_TASKWAIT_MISSING)
      foundTaskwait = true;
    if (r.bugType ==
        concurrency::ConcurrencyBugType::OPENMP_NOWAIT_MISSING_BARRIER)
      foundNowait = true;
    if (r.bugType == concurrency::ConcurrencyBugType::OPENMP_MISSING_FLUSH)
      foundMissingFlush = true;
  }
  EXPECT_TRUE(foundTaskwait);
  EXPECT_TRUE(foundNowait);
  EXPECT_TRUE(foundMissingFlush);
}

TEST_F(ConcurrencyCheckerTest,
       CondVarAndLockMismatchDetectConditionalPathHazards) {
  const char *source = R"(
    @cv = global i8 0
    @m = global i8 0
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)
    declare i32 @pthread_cond_wait(i8*, i8*)
    declare void @log_err()

    define void @cond_wait_partial_lock(i1 %flag) {
    entry:
      br i1 %flag, label %lock_bb, label %wait_bb
    lock_bb:
      call i32 @pthread_mutex_lock(i8* @m)
      br label %wait_bb
    wait_bb:
      call i32 @pthread_cond_wait(i8* @cv, i8* @m)
      ret void
    }

    define void @conditional_double_lock(i1 %flag) {
    entry:
      br i1 %flag, label %first_lock, label %merge
    first_lock:
      call i32 @pthread_mutex_lock(i8* @m)
      br label %merge
    merge:
      call i32 @pthread_mutex_lock(i8* @m)
      call i32 @pthread_mutex_unlock(i8* @m)
      ret void
    }

    define i32 @multiblock_early_leak(i1 %err, i1 %log) {
    entry:
      call i32 @pthread_mutex_lock(i8* @m)
      br i1 %err, label %cleanup, label %normal_unlock
    normal_unlock:
      call i32 @pthread_mutex_unlock(i8* @m)
      br label %cleanup
    cleanup:
      br i1 %log, label %do_log, label %ret_bb
    do_log:
      call void @log_err()
      br label %ret_bb
    ret_bb:
      ret i32 0
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  concurrency::ConcurrencyContext ctx(*module);
  mhp::LockSetAnalysis lsa(ctx);
  lsa.analyze();

  concurrency::ConditionVariableChecker cvChecker(
      *module, ThreadAPI::getThreadAPI(), &lsa);
  cvChecker.setContext(&ctx);
  auto cvReports = cvChecker.checkConditionVariables();
  bool foundPartialMutex = false;
  for (const auto &r : cvReports) {
    if (r.description.find("may not be held on all paths") !=
        std::string::npos) {
      foundPartialMutex = true;
    }
  }
  EXPECT_TRUE(foundPartialMutex);

  concurrency::LockMismatchChecker lmChecker(*module, &lsa,
                                             ThreadAPI::getThreadAPI());
  lmChecker.setContext(&ctx);
  auto lmReports = lmChecker.checkLockMisuse();
  bool foundCondDoubleLock = false;
  bool foundMultiBlockLeak = false;
  for (const auto &r : lmReports) {
    if (r.description.find("Potential double lock") != std::string::npos)
      foundCondDoubleLock = true;
    if (r.description.find("early-exit") != std::string::npos)
      foundMultiBlockLeak = true;
  }
  EXPECT_TRUE(foundCondDoubleLock);
  EXPECT_TRUE(foundMultiBlockLeak);
}

TEST_F(ConcurrencyCheckerTest,
       DataRaceCheckerDetectsMixedSizeOverlappingAtomics) {
  const char *source = R"(
    @buf = global i64 0, align 8
    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)

    define i8* @w32(i8* %arg) {
    entry:
      %p32 = bitcast i64* @buf to i32*
      store atomic i32 1, i32* %p32 monotonic, align 4
      ret i8* null
    }

    define i8* @w64(i8* %arg) {
    entry:
      store atomic i64 2, i64* @buf monotonic, align 8
      ret i8* null
    }

    define i32 @main() {
    entry:
      %t1 = alloca i8
      %t2 = alloca i8
      call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @w32, i8* null)
      call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @w64, i8* null)
      ret i32 0
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  concurrency::ConcurrencyChecker checker(*module);
  checker.enableDeadlockCheck(false);
  checker.enableAtomicityCheck(false);
  checker.enableCondVarCheck(false);
  checker.enableLockMismatchCheck(false);
  checker.enableOpenMPCheck(false);
  checker.enableMPICheck(false);
  checker.enableCUDACheck(false);
  checker.enableLinuxKernelCheck(false);
  checker.enableStarvationCheck(false);
  checker.runAnalyses();
  checker.checkDataRaces();
  EXPECT_GE(checker.getStatistics().dataRacesFound, 1u);
}

TEST_F(ConcurrencyCheckerTest,
       AtomicityCheckerDetectsSameFunctionSelfOverlapWRWAndExternalPtr) {
  // 1. Classic same-function multi-instance counter++ (only 2 static accesses).
  {
    const char *selfIncSource = R"(
      @shared = global i32 0, align 4
      declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)

      define i8* @worker(i8* %arg) {
      entry:
        %v = load i32, i32* @shared, align 4
        %n = add i32 %v, 1
        store i32 %n, i32* @shared, align 4
        ret i8* null
      }

      define i32 @main() {
      entry:
        %t1 = alloca i8
        %t2 = alloca i8
        call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @worker, i8* null)
        call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @worker, i8* null)
        ret i32 0
      }
    )";
    auto mod = parseModule(selfIncSource);
    ASSERT_NE(mod, nullptr);
    concurrency::ConcurrencyChecker checker(*mod);
    checker.enableDataRaceCheck(false);
    checker.enableDeadlockCheck(false);
    checker.enableCondVarCheck(false);
    checker.enableLockMismatchCheck(false);
    checker.enableOpenMPCheck(false);
    checker.enableMPICheck(false);
    checker.enableCUDACheck(false);
    checker.enableLinuxKernelCheck(false);
    checker.enableStarvationCheck(false);
    checker.enableAtomicityCheck(true);
    checker.runAnalyses();
    checker.checkAtomicityViolations();
    EXPECT_GT(checker.getStatistics().atomicityViolationsFound, 0u);
  }

  // 2. Unlocked W-R-W intermediate write exposed to concurrent read +
  //    pointer returned from external call (must NOT be pruned as thread-local).
  {
    const char *wrwSource = R"(
      declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
      declare i32* @get_shared_cell()

      define i8* @writer(i8* %arg) {
      entry:
        %p = call i32* @get_shared_cell()
        store i32 1, i32* %p, align 4
        store i32 2, i32* %p, align 4
        ret i8* null
      }

      define i8* @reader(i8* %arg) {
      entry:
        %p = call i32* @get_shared_cell()
        %v = load i32, i32* %p, align 4
        ret i8* null
      }

      define i32 @main() {
      entry:
        %t1 = alloca i8
        %t2 = alloca i8
        call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @writer, i8* null)
        call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @reader, i8* null)
        ret i32 0
      }
    )";
    auto mod = parseModule(wrwSource);
    ASSERT_NE(mod, nullptr);
    concurrency::ConcurrencyChecker checker(*mod);
    checker.enableDataRaceCheck(false);
    checker.enableDeadlockCheck(false);
    checker.enableCondVarCheck(false);
    checker.enableLockMismatchCheck(false);
    checker.enableOpenMPCheck(false);
    checker.enableMPICheck(false);
    checker.enableCUDACheck(false);
    checker.enableLinuxKernelCheck(false);
    checker.enableStarvationCheck(false);
    checker.enableAtomicityCheck(true);
    checker.runAnalyses();
    checker.checkAtomicityViolations();
    EXPECT_GT(checker.getStatistics().atomicityViolationsFound, 0u);
  }
}

TEST_F(ConcurrencyCheckerTest,
       DeadlockCheckerDetectsOrphanThirdBarrierWaitAfterJoin) {
  const char *source = R"(
    @bar = global i8 0
    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
    declare i32 @pthread_join(i8*, i8**)
    declare i32 @pthread_barrier_wait(i8*)

    define i8* @w1(i8* %arg) {
    entry:
      call i32 @pthread_barrier_wait(i8* @bar)
      ret i8* null
    }

    define i8* @w2(i8* %arg) {
    entry:
      call i32 @pthread_barrier_wait(i8* @bar)
      ret i8* null
    }

    define i32 @main() {
    entry:
      %t1 = alloca i8
      %t2 = alloca i8
      call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @w1, i8* null)
      call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @w2, i8* null)
      call i32 @pthread_join(i8* %t1, i8** null)
      call i32 @pthread_join(i8* %t2, i8** null)
      call i32 @pthread_barrier_wait(i8* @bar)
      ret i32 0
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  concurrency::ConcurrencyChecker checker(*module);
  checker.enableDataRaceCheck(false);
  checker.enableAtomicityCheck(false);
  checker.enableCondVarCheck(false);
  checker.enableLockMismatchCheck(false);
  checker.enableOpenMPCheck(false);
  checker.enableMPICheck(false);
  checker.enableCUDACheck(false);
  checker.enableLinuxKernelCheck(false);
  checker.enableStarvationCheck(false);
  checker.enableDeadlockCheck(true);
  checker.runAnalyses();
  checker.checkDeadlocks();
  EXPECT_GE(checker.getStatistics().deadlocksFound, 1u);
}

TEST_F(ConcurrencyCheckerTest,
       LockMismatchDetectsWrapperAcquireLeakAndConditionalUnlock) {
  const char *source = R"(
    @g = global i8 0
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)

    define void @acquire_wrapper(i8* %m) {
    entry:
      call i32 @pthread_mutex_lock(i8* %m)
      ret void
    }

    define i32 @caller_forgets_unlock() {
    entry:
      call void @acquire_wrapper(i8* @g)
      ret i32 0
    }

    define void @conditional_unlock(i1 %cond) {
    entry:
      br i1 %cond, label %lock_bb, label %merge
    lock_bb:
      call i32 @pthread_mutex_lock(i8* @g)
      br label %merge
    merge:
      call i32 @pthread_mutex_unlock(i8* @g)
      ret void
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  mhp::LockSetAnalysis lsa(*module);
  lsa.analyze();
  concurrency::LockMismatchChecker checker(*module, &lsa,
                                           ThreadAPI::getThreadAPI());
  auto reports = checker.checkLockMisuse();

  bool foundWrapperLeak = false;
  bool foundCondUnlock = false;
  for (const auto &r : reports) {
    if (r.description.find("Lock leak") != std::string::npos)
      foundWrapperLeak = true;
    if (r.description.find("Potential unlock without holding") !=
        std::string::npos)
      foundCondUnlock = true;
  }
  EXPECT_TRUE(foundWrapperLeak);
  EXPECT_TRUE(foundCondUnlock);
}

TEST_F(ConcurrencyCheckerTest,
       OpenMPDetectsInterprocBarrierInCriticalCopyprivateOutsideSingleAndBitcastFork) {
  const char *source = R"(
    declare void @__kmpc_critical(i8*, i32, i8*)
    declare void @__kmpc_end_critical(i8*, i32, i8*)
    declare void @__kmpc_barrier(i8*, i32)
    declare i32 @__kmpc_single(i8*, i32)
    declare void @__kmpc_end_single(i8*, i32)
    declare void @__kmpc_copyprivate(i8*, i32, i64, i8*, i8*, i32)
    declare void @__kmpc_fork_call(i8*, i32, i8*, ...)

    define void @barrier_helper() {
    entry:
      call void @__kmpc_barrier(i8* null, i32 0)
      ret void
    }

    define void @crit_calls_helper() {
    entry:
      call void @__kmpc_critical(i8* null, i32 0, i8* null)
      call void @barrier_helper()
      call void @__kmpc_end_critical(i8* null, i32 0, i8* null)
      ret void
    }

    define void @copyprivate_after_single() {
    entry:
      %s = call i32 @__kmpc_single(i8* null, i32 0)
      call void @__kmpc_end_single(i8* null, i32 0)
      call void @__kmpc_copyprivate(i8* null, i32 0, i64 4, i8* null, i8* null, i32 0)
      ret void
    }

    define void @inner_parallel(i32* %gtid, i32* %btid) {
    entry:
      call void (i8*, i32, i8*, ...) @__kmpc_fork_call(i8* null, i32 0, i8* null)
      ret void
    }

    define void @outer_parallel() {
    entry:
      call void (i8*, i32, i8*, ...) @__kmpc_fork_call(
          i8* null, i32 0, i8* bitcast (void (i32*, i32*)* @inner_parallel to i8*))
      ret void
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  concurrency::OpenMPChecker checker(*module, nullptr,
                                     ThreadAPI::getThreadAPI());
  auto reports = checker.checkOpenMPBugs();

  bool foundBarrierInCrit = false;
  bool foundCopyprivateOutside = false;
  bool foundNestedParallel = false;
  for (const auto &r : reports) {
    if (r.bugType == concurrency::ConcurrencyBugType::OMP_BARRIER_IN_CRITICAL)
      foundBarrierInCrit = true;
    if (r.bugType == concurrency::ConcurrencyBugType::OMP_COPYIN_NOT_SHARED)
      foundCopyprivateOutside = true;
    if (r.bugType ==
        concurrency::ConcurrencyBugType::OMP_NESTED_PARALLEL_DISABLED)
      foundNestedParallel = true;
  }
  EXPECT_TRUE(foundBarrierInCrit);
  EXPECT_TRUE(foundCopyprivateOutside);
  EXPECT_TRUE(foundNestedParallel);
}

TEST_F(ConcurrencyCheckerTest,
       StarvationCheckerReportsBarrierWaitWhileHoldingMutex) {
  const char *source = R"(
    @mtx = global i8 0
    @bar = global i8 0
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)
    declare i32 @pthread_barrier_wait(i8*)

    define void @bad_barrier_under_lock() {
    entry:
      call i32 @pthread_mutex_lock(i8* @mtx)
      call i32 @pthread_barrier_wait(i8* @bar)
      call i32 @pthread_mutex_unlock(i8* @mtx)
      ret void
    }
  )";

  auto module = parseModule(source);
  ASSERT_NE(module, nullptr);

  mhp::LockSetAnalysis lsa(*module);
  lsa.analyze();
  concurrency::StarvationChecker checker(*module, lsa);
  EXPECT_FALSE(checker.checkStarvation().empty());
}
