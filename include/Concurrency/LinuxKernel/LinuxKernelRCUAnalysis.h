/**
 * @file LinuxKernelRCUAnalysis.h
 * @brief Linux Kernel RCU (Read-Copy-Update) Analysis
 *
 * This file provides analysis for RCU synchronization including
 * read-side critical sections, grace periods, and callback scheduling.
 *
 * @author Lotus Analysis Framework
 * @date 2026
 * @ingroup Concurrency
 */

#pragma once

#include "Concurrency/LinuxKernel/LinuxKernelOperation.h"
#include "Concurrency/LinuxKernel/LinuxKernelProcessModel.h"

#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace kernel {

class LinuxKernelProcessModel;

class LinuxKernelRCUAnalysis {
public:
  explicit LinuxKernelRCUAnalysis(const LinuxKernelProcessModel &model)
      : process_model_(model) {}

  void analyzeRCU();

  struct RCUCriticalSection {
    const llvm::Instruction *read_lock = nullptr;
    const llvm::Instruction *read_unlock = nullptr;
    const llvm::Function *function = nullptr;
    const llvm::Value *domain = nullptr;
    RCUFlavor flavor = RCUFlavor::UNKNOWN;

    std::vector<const llvm::Instruction *> protected_accesses;

    bool has_sync = false;
    const llvm::Instruction *sync_point = nullptr;
  };

  struct RCUGracePeriod {
    const llvm::Instruction *sync_inst = nullptr;
    const llvm::Function *function = nullptr;
    const llvm::Value *domain = nullptr;
    RCUFlavor flavor = RCUFlavor::UNKNOWN;
    std::vector<const llvm::Instruction *> callbacks;
  };

  std::vector<RCUCriticalSection> getReadSideSections() const {
    return read_sections_;
  }

  std::vector<RCUGracePeriod> getGracePeriods() const { return grace_periods_; }

  std::vector<const llvm::Instruction *> findReadSideWithoutGracePeriod() const;

  std::vector<std::pair<const llvm::Instruction *, const llvm::Instruction *>>
  findRCUConflicts() const;

  std::vector<const llvm::Instruction *> findRCUDoubleFree() const;

  std::vector<const llvm::Instruction *> findDerefAfterFree() const;

  std::vector<const llvm::Instruction *> findUnsafeReclamation() const;

  std::vector<const llvm::Instruction *> findDerefInWrongSection() const;

  const std::unordered_map<std::string, size_t> &getRCUDiagnostics() const {
    return rcu_diagnostics_;
  }

private:
  const LinuxKernelProcessModel &process_model_;
  std::vector<RCUCriticalSection> read_sections_;
  std::vector<RCUGracePeriod> grace_periods_;
  std::map<const llvm::Instruction *,
           std::set<std::pair<RCUFlavor, const llvm::Value *>>>
      inst_must_rcu_sections_;
  mutable std::unordered_map<std::string, size_t> rcu_diagnostics_;

  void identifyReadSections();
  void identifyGracePeriods();
  void matchCallbacksToGracePeriods();

  bool isWithinRCUSection(const llvm::Instruction *inst,
                          RCUFlavor required_flavor = RCUFlavor::UNKNOWN,
                          const llvm::Value *required_domain = nullptr) const;
  const RCUCriticalSection *
  getEnclosingSection(const llvm::Instruction *inst) const;
};

} // namespace kernel

