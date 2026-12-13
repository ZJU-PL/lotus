/** @file DeadlockChecker.h @brief Deadlock detection checker for concurrent programs. */
#pragma once

#include "Concurrency/LockSet/LockSetAnalysis.h"
#include "Checker/Concurrency/ConcurrencyBugReport.h"
#include "Concurrency/MHP/HappensBeforeAnalysis.h"
#include "Concurrency/MHP/IMHPAnalysis.h"
#include "Concurrency/API/ThreadAPI.h"

#include <string>
#include <unordered_map>
#include <vector>

#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

namespace lotus {
class AliasAnalysisWrapper;
} // namespace lotus

namespace concurrency {

/**
 * @brief Specialized checker for deadlock detection (Goblint-style)
 *
 * Detects potential deadlocks by:
 * 1. Building a lock-order graph (edge L' -> L when L is acquired while holding
 * L')
 * 2. Finding cycles in the graph via DFS
 * 3. Reporting a deadlock only when all acquire events in the cycle may happen
 *    in parallel (MHP), so the cycle can actually occur at runtime.
 */
class DeadlockChecker {
public:
  explicit DeadlockChecker(llvm::Module &module,
                           mhp::LockSetAnalysis *locksetAnalysis,
                           mhp::IMHPAnalysis *mhpAnalysis,
                           lotus::HappensBeforeAnalysis *hbAnalysis,
                           ThreadAPI *threadAPI);

  /**
   * @brief Check for deadlocks in the module
   * @return Vector of deadlock reports
   */
  std::vector<ConcurrencyBugReport> checkDeadlocks();

  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    m_aliasAnalysis = aa;
  }

  bool cycleSearchBudgetExceeded() const { return m_cycleBudgetExceeded; }

private:
  // Analysis components
  llvm::Module &m_module;
  mhp::LockSetAnalysis *m_locksetAnalysis;
  mhp::IMHPAnalysis *m_mhpAnalysis;
  lotus::HappensBeforeAnalysis *m_hbAnalysis;
  ThreadAPI *m_threadAPI;
  lotus::AliasAnalysisWrapper *m_aliasAnalysis = nullptr;
  mutable bool m_cycleBudgetExceeded = false;

  struct LockOrderEdge {
    mhp::LockID toLock = nullptr;
    const llvm::Instruction *acquireInst = nullptr;
    mhp::LockSet gateLocks;
    bool heldExclusive = true;
    bool reqExclusive = true;
  };
  using LockOrderGraph =
      std::unordered_map<mhp::LockID, std::vector<LockOrderEdge>>;

  void buildLockOrderGraph(LockOrderGraph &graph) const;
  bool cycleCanHappenInParallel(
      const std::vector<const llvm::Instruction *> &acquireInsts) const;
  bool cycleHasCommonGateLock(
      const std::vector<LockOrderEdge> &cycleEdges,
      const std::vector<mhp::LockID> &cycleLocks) const;
  std::vector<std::vector<std::pair<mhp::LockID, LockOrderEdge>>>
  findLockOrderCycles(const LockOrderGraph &graph) const;

  bool isLockOperation(const llvm::Instruction *inst) const;
  mhp::LockID getLockID(const llvm::Instruction *inst) const;
  std::string getLockDescription(mhp::LockID lock) const;
  const llvm::Instruction *
  findMatchingUnlock(const llvm::Instruction *lockInst) const;
  std::vector<ConcurrencyBugReport> detectLostWakeups() const;
  std::vector<ConcurrencyBugReport> detectBarrierDivergence() const;
  bool isSameValue(const llvm::Value *lhs, const llvm::Value *rhs) const;
  std::string describeValue(const llvm::Value *value) const;
};

} // namespace concurrency

