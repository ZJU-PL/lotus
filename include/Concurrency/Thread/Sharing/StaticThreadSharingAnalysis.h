#pragma once

#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"

namespace seadsa {
class Graph;
class Node;
class Cell;
class GlobalAnalysis;
} // namespace seadsa

namespace lotus {

class StaticThreadSharingAnalysis : public llvm::ModulePass {
public:
  enum class SharingClassification {
    DefinitelyThreadLocal,
    MaybeShared,
    DefinitelyShared
  };

  static char ID;
  StaticThreadSharingAnalysis();

  bool runOnModule(llvm::Module &M) override;
  void getAnalysisUsage(llvm::AnalysisUsage &AU) const override;
  llvm::StringRef getPassName() const override {
    return "Static Thread Sharing Analysis";
  }

  /// Returns true if the memory accessed by this instruction is shared among
  /// threads
  bool isShared(const llvm::Instruction *Inst) const;

  /// Returns true if the object (represented by allocation site) is shared
  bool isShared(const llvm::Value *AllocSite) const;

  SharingClassification classify(const llvm::Instruction *Inst) const;
  SharingClassification classify(const llvm::Value *AllocSite) const;

private:
  struct AccessInfo {
    std::set<const llvm::Function *> Readers; // Thread Entry Functions
    std::set<const llvm::Function *> Writers; // Thread Entry Functions
    uint64_t MaxAccessBytes = 1;
  };

  // Map from Allocation Site -> Field Offset -> AccessInfo
  // Field Offset -1 means "array" or "whole object" or "unknown"
  using FieldAccessMap = std::map<int, AccessInfo>;
  using AllocAccessMap =
      std::unordered_map<const llvm::Value *, FieldAccessMap>;

  AllocAccessMap m_allocAccesses;

  // Reference to SeaDSA analysis result
  seadsa::GlobalAnalysis *m_dsa;
  mutable std::unordered_map<
      const seadsa::Graph *,
      std::unordered_map<const seadsa::Node *, std::vector<const llvm::Value *>>>
      m_graph_global_keys_cache;
  mutable std::unordered_map<const llvm::Value *, SharingClassification>
      m_alloc_classification_cache;

  // Set of thread entry functions
  std::vector<const llvm::Function *> m_threads;
  std::unordered_map<const llvm::Function *, unsigned> m_thread_spawn_counts;
  std::set<const llvm::Function *> m_fork_functions;
  std::set<const llvm::Function *> m_visited_functions;
  std::unordered_set<const llvm::Value *> m_non_escaping_allocas;
  bool m_threads_complete = true;
  bool m_access_paths_complete = true;

  void findStaticThreads(llvm::Module &M);
  void visitThread(const llvm::Function *ThreadEntry);
  void visitMethod(const llvm::Function *F, const llvm::Function *ThreadEntry,
                   std::set<const llvm::Function *> &Visited);

  void recordAccess(const llvm::Value *Ptr, bool isWrite,
                    const llvm::Function *ThreadEntry, seadsa::Graph &G,
                    bool forceSummary = false, uint64_t accessBytes = 1);

  // Helper to check if a thread runs multiple times (heuristic)
  bool isMultiRunThread(const llvm::Function *ThreadEntry) const;
};

} // namespace lotus

