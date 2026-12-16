// The reverse call graph, bounded call chains and per-finding ordinal matching
// are identical for all native domains. Only the two state queries below
// require a concrete abstract domain.
#include "Verification/Plasma/Checker/NativePropertyRunner.h"

#include "llvm/IR/DebugInfoMetadata.h"

#include <functional>
#include <map>
#include <tuple>

namespace lotus {
namespace plasma {
namespace detail {

static std::string formatDiagCallFrame(const DiagCallSite &cs) {
  std::string out = cs.caller ? cs.caller->getName().str() : "<unknown>";
  if (cs.callInst && cs.callInst->getDebugLoc()) {
    const unsigned line = cs.callInst->getDebugLoc()->getLine();
    if (line > 0) {
      out += ":" + std::to_string(line);
      return out;
    }
  }
  std::string bbName = (cs.callBB && cs.callBB->hasName())
                           ? cs.callBB->getName().str()
                           : "(unnamed)";
  out += "::" + bbName;
  if (cs.multiCallInBlock) {
    out += "#" + std::to_string(cs.ordinalInBlock);
  }
  return out;
}

void diagnoseWarningContextsImpl(
    const NativeCheckContext &ctx, PropertyCheckReport &report,
    llvm::function_ref<bool(const llvm::BasicBlock *)> hasReachableCallerState,
    llvm::function_ref<bool(const DiagnosticContext &, PropertyCheckReport &)>
        checkContext) {
  // Group Warning/Error finding indices by suspect function.
  std::unordered_map<const llvm::Function *, std::vector<std::size_t>>
      suspectFindingIndices;
  std::vector<const llvm::Function *> suspectFuncs;
  for (std::size_t idx = 0; idx < report.findings.size(); ++idx) {
    const PropertyCheckFinding &f = report.findings[idx];
    if (f.verdict != PropertyVerdict::Warning &&
        f.verdict != PropertyVerdict::Error) {
      continue;
    }
    const llvm::Function *F = f.function;
    if (!F || F->isDeclaration() || F->empty() ||
        F->size() > ctx.contextDiagnosisMaxBlocks) {
      continue;
    }
    auto &vec = suspectFindingIndices[F];
    if (vec.empty()) {
      suspectFuncs.push_back(F);
    }
    vec.push_back(idx);
  }
  if (suspectFuncs.empty()) {
    return;
  }

  // Build reverse direct call map over reachable module functions.
  std::unordered_map<const llvm::Function *, std::vector<DiagCallSite>>
      callersOf;
  for (const llvm::Function *caller : ctx.targetFunctions) {
    if (!caller || caller->isDeclaration() || caller->empty()) {
      continue;
    }
    for (const llvm::BasicBlock &BB : *caller) {
      std::unordered_map<const llvm::Function *, unsigned> countInBB;
      std::vector<DiagCallSite> bbSites;
      for (const llvm::Instruction &I : BB) {
        const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!CB || llvm::isa<llvm::InvokeInst>(CB)) {
          continue;
        }
        const llvm::Function *callee = CB->getCalledFunction();
        if (!callee || callee->isDeclaration() || callee->empty()) {
          continue;
        }
        const unsigned ord = ++countInBB[callee];
        bbSites.push_back(DiagCallSite{caller, &BB, CB, callee, ord, false});
      }
      for (DiagCallSite &s : bbSites) {
        if (countInBB[s.callee] > 1) {
          s.multiCallInBlock = true;
        }
        callersOf[s.callee].push_back(s);
      }
    }
  }

  using Chain = std::vector<DiagCallSite>;
  std::function<void(const llvm::Function *, unsigned,
                     std::unordered_set<const llvm::Function *> &,
                     const Chain &, std::vector<Chain> &, bool &)>
      collectChains = [&](const llvm::Function *curFn, unsigned depthLeft,
                          std::unordered_set<const llvm::Function *> &visited,
                          const Chain &suffix, std::vector<Chain> &out,
                          bool &truncated) {
        if (out.size() >= ctx.contextDiagnosisMaxContexts) {
          truncated = true;
          return;
        }
        auto it = callersOf.find(curFn);
        if (it == callersOf.end() || it->second.empty()) {
          return;
        }
        for (const DiagCallSite &site : it->second) {
          if (out.size() >= ctx.contextDiagnosisMaxContexts) {
            truncated = true;
            break;
          }
          if (!hasReachableCallerState(site.callBB)) {
            continue;
          }
          Chain curChain;
          curChain.reserve(1 + suffix.size());
          curChain.push_back(site);
          curChain.insert(curChain.end(), suffix.begin(), suffix.end());

          const bool canExpand =
              depthLeft > 1 && site.caller &&
              site.caller->size() <= ctx.contextDiagnosisMaxBlocks &&
              !visited.count(site.caller) &&
              callersOf.find(site.caller) != callersOf.end() &&
              !callersOf.at(site.caller).empty();
          if (canExpand) {
            const std::size_t before = out.size();
            visited.insert(site.caller);
            collectChains(site.caller, depthLeft - 1, visited, curChain, out,
                          truncated);
            visited.erase(site.caller);
            if (out.size() > before) {
              continue;
            }
          }
          out.push_back(std::move(curChain));
        }
      };

  struct FindingKey {
    const llvm::BasicBlock *bb = nullptr;
    const llvm::Instruction *inst = nullptr;
    PropertyKind kind = PropertyKind::Assertion;
    std::size_t ordinal = 0;
    bool operator<(const FindingKey &o) const {
      if (bb != o.bb)
        return bb < o.bb;
      if (inst != o.inst)
        return inst < o.inst;
      if (kind != o.kind)
        return kind < o.kind;
      return ordinal < o.ordinal;
    }
  };

  // Record the deterministic emission ordinal of each finding within
  // (function, bb, inst, kind) so multi-check instructions (e.g. memcpy/strstr
  // checking two pointer operands) match 1-to-1 with context re-checks.
  std::vector<std::size_t> findingOrdinals(report.findings.size(), 0);
  {
    std::map<std::tuple<const llvm::BasicBlock *, const llvm::Instruction *,
                        PropertyKind>,
             std::size_t>
        occCount;
    for (std::size_t i = 0; i < report.findings.size(); ++i) {
      const PropertyCheckFinding &f = report.findings[i];
      findingOrdinals[i] =
          occCount[{f.block, f.instruction, f.kind}]++;
    }
  }

  for (const llvm::Function *callee : suspectFuncs) {
    std::vector<Chain> chains;
    std::unordered_set<const llvm::Function *> visited;
    visited.insert(callee);
    bool truncated = false;
    collectChains(callee, ctx.contextDiagnosisDepth, visited, Chain{}, chains,
                  truncated);
    if (chains.empty()) {
      continue;
    }

    const auto &indices = suspectFindingIndices.at(callee);
    if (truncated) {
      for (std::size_t idx : indices) {
        report.findings[idx].contextDiagnosisTruncated = true;
      }
    }
    std::unordered_set<const llvm::BasicBlock *> warnBlocks;
    std::vector<const llvm::BasicBlock *> orderedWarnBlocks;
    std::map<FindingKey, std::vector<std::size_t>> findingLookup;
    for (std::size_t idx : indices) {
      const PropertyCheckFinding &f = report.findings[idx];
      if (f.block && warnBlocks.insert(f.block).second) {
        orderedWarnBlocks.push_back(f.block);
      }
      findingLookup[FindingKey{f.block, f.instruction, f.kind,
                               findingOrdinals[idx]}]
          .push_back(idx);
    }

    for (const Chain &chain : chains) {
      PropertyCheckReport ctxReport;
      const bool reachable = checkContext(
          {callee, chain, warnBlocks, orderedWarnBlocks}, ctxReport);
      std::vector<std::string> stackLabels;
      stackLabels.reserve(chain.size());
      for (const DiagCallSite &cs : chain) {
        stackLabels.push_back(formatDiagCallFrame(cs));
      }

      if (!reachable) {
        for (std::size_t idx : indices) {
          report.findings[idx].contextVerdicts.push_back(
              symabs_ai::PropertyContextVerdict{PropertyVerdict::Unreachable,
                                                stackLabels});
        }
        continue;
      }

      std::map<std::tuple<const llvm::BasicBlock *, const llvm::Instruction *,
                          PropertyKind>,
               std::size_t>
          ctxOccCount;
      for (const PropertyCheckFinding &cf : ctxReport.findings) {
        const std::size_t occ =
            ctxOccCount[{cf.block, cf.instruction, cf.kind}]++;
        auto lkIt = findingLookup.find(
            FindingKey{cf.block, cf.instruction, cf.kind, occ});
        if (lkIt == findingLookup.end() && occ > 0 &&
            cf.verdict == PropertyVerdict::Unreachable) {
          // If an instruction became unreachable after an earlier trap,
          // checkBlockNativeErased emits a single Unreachable finding (occ=0).
          lkIt = findingLookup.find(
              FindingKey{cf.block, cf.instruction, cf.kind, 0});
        }
        if (lkIt == findingLookup.end()) {
          continue;
        }
        for (std::size_t origIdx : lkIt->second) {
          report.findings[origIdx].contextVerdicts.push_back(
              symabs_ai::PropertyContextVerdict{cf.verdict, stackLabels});
        }
      }
    }
  }
}

} // namespace detail
} // namespace plasma
} // namespace lotus
