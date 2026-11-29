#pragma once

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Alias/UnificationBased/seadsa/AllocWrapInfo.hh"
#include "Alias/UnificationBased/seadsa/CompleteCallGraph.hh"
#include "Alias/UnificationBased/seadsa/DsaLibFuncInfo.hh"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "Alias/UnificationBased/seadsa/Graph.hh"

#include <memory>

#include <llvm/Analysis/CallGraph.h>

namespace lotus {

/// AllocWrapInfo extended with fresh allocator declarations from
/// AliasSpecManager (e.g., xmalloc, xstrdup, aligned_alloc, etc.).
class LotusAllocWrapInfo final : public seadsa::AllocWrapInfo {
public:
  explicit LotusAllocWrapInfo(llvm::TargetLibraryInfoWrapperPass *tliWrapper)
      : seadsa::AllocWrapInfo(tliWrapper) {}

  void addFreshAllocatorName(llvm::StringRef name) { m_allocs.insert(name); }
  void addDeallocatorName(llvm::StringRef name) { m_deallocs.insert(name); }
};

struct AliasAnalysisWrapper::SeaDsaState {
  std::unique_ptr<LotusAllocWrapInfo> allocInfo;
  std::unique_ptr<seadsa::DsaLibFuncInfo> dsaLibFuncInfo;
  std::unique_ptr<llvm::CallGraph> globalCG;
  std::unique_ptr<llvm::CallGraph> completeCGInput;
  std::unique_ptr<seadsa::CompleteCallGraphAnalysis> completeCG;
  std::unique_ptr<seadsa::Graph::SetFactory> setFactory;
  std::unique_ptr<seadsa::GlobalAnalysis> globalAnalysis;
  bool isContextSensitive = false;
};

} // namespace lotus
