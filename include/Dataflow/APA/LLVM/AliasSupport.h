#pragma once

#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/MemoryLocation.h"

#include "Dataflow/ControlFlow/InterCFG.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace llvm {
class CallBase;
class Function;
class Instruction;
class Module;
class Value;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
} // namespace lotus

namespace elimination {

/// Lightweight unified pointer-alias and call-effect oracle for APA analyses.
///
/// Wraps either a caller-supplied llvm::AAResults* (for LLVM pass integration)
/// or a whole-program lotus::AliasAnalysisWrapper* (defaulting to DyckAA), or
/// explicitly disabled mode (`none()`). Memoizes DyckAA equivalence-class IDs
/// and per-function transitive modification summaries to keep large module
/// analyses fast.
class AliasOracle final {
public:
  struct Impl;
  static constexpr std::uint32_t kUnknownClassId = 0xFFFFFFFFu;

  AliasOracle() = default;

  static AliasOracle none();
  static AliasOracle fromLLVMAA(llvm::AAResults *AA);
  static AliasOracle fromWrapper(lotus::AliasAnalysisWrapper *PTA,
                                 llvm::Module *M = nullptr);
  static AliasOracle defaultDyckAA(llvm::Module *M);
  static AliasOracle resolve(llvm::AAResults *AA, llvm::Module *M);

  bool isEnabled() const { return Enabled && (AA != nullptr || PTA != nullptr); }
  bool usesLLVMAA() const { return AA != nullptr; }
  bool usesWrapper() const { return PTA != nullptr; }
  llvm::AAResults *llvmAA() const { return AA; }
  lotus::AliasAnalysisWrapper *wrapper() const { return PTA; }

  /// Returns an O(1)-comparable DyckAA equivalence-class ID for Ptr, or
  /// kUnknownClassId when backed by non-class AA or untracked pointers.
  std::uint32_t getClassId(const llvm::Value *Ptr) const;

  bool mayAlias(const llvm::Value *PtrA, const llvm::Value *PtrB) const;
  bool mayAlias(const llvm::Value *PtrA, const llvm::MemoryLocation &LocA,
                const llvm::Value *PtrB,
                const llvm::MemoryLocation &LocB) const;

  bool mustAlias(const llvm::Value *PtrA, const llvm::Value *PtrB) const;
  bool mustAlias(const llvm::Value *PtrA, const llvm::MemoryLocation &LocA,
                 const llvm::Value *PtrB,
                 const llvm::MemoryLocation &LocB) const;

  /// Returns true if Call may modify memory at Ptr/Loc. Uses LLVM AAResults
  /// ModRef when present; otherwise uses transitive module ModSummary (when all
  /// resolved callees are defined) and falls back to argument aliasing +
  /// non-captured alloca checks for opaque/external calls.
  bool mayCallModify(const llvm::CallBase *Call, const llvm::Value *Ptr,
                     const llvm::MemoryLocation &Loc) const;
  bool mayCallModify(const llvm::CallBase *Call, const llvm::Value *Ptr) const;

  /// Returns true if Ptr's underlying object is provably immutable memory
  /// (constant global, null pointer constant, or function symbol).
  static bool isImmutableMemory(const llvm::Value *Ptr);

  std::vector<llvm::Function *>
  getCalleesOfCallAt(llvm::Instruction *Inst) const;

private:
  bool Enabled = false;
  llvm::AAResults *AA = nullptr;
  lotus::AliasAnalysisWrapper *PTA = nullptr;
  std::shared_ptr<const Impl> Data;
};

/// Returns a thread-local fingerprinted DyckAA wrapper for M (or nullptr if M
/// is null). Automatically refreshes if M changes structurally.
std::shared_ptr<lotus::AliasAnalysisWrapper>
getOrCreateSharedDyckAA(llvm::Module *M);

/// Creates a fresh AliasAnalysisWrapper for M from an --aa specification string
/// ("dyck" default, "none"/"off"/"disabled" returns nullptr, or any
/// lotus::parseAAConfigFromString name). Throws std::invalid_argument on
/// unknown spec strings.
std::shared_ptr<lotus::AliasAnalysisWrapper>
createConfiguredPTA(llvm::Module &M, llvm::StringRef AASpec);

/// Validates an --aa specification string without running pointer analysis.
bool isValidAASpec(llvm::StringRef AASpec);

/// Builds an LLVMInterCFG that uses PTA::getIndirectCallTargets when resolving
/// indirect calls (or direct calls only when PTA is nullptr).
std::unique_ptr<dataflow::controlflow::LLVMInterCFG>
makeInterCFG(llvm::Module *M, lotus::AliasAnalysisWrapper *PTA);

/// Builds an LLVMInterCFG backed by getOrCreateSharedDyckAA(M).
std::unique_ptr<dataflow::controlflow::LLVMInterCFG>
makeDefaultInterCFG(llvm::Module *M);

} // namespace elimination
