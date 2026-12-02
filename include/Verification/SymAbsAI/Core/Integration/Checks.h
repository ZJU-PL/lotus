/**
 * @file Checks.h
 * @brief Checker helpers for assertion violation and runtime/memory-safety reporting.
 *
 * Provides structure post-analysis checkers (Assertion, DivisionByZero,
 * ShiftOutOfBounds, SignedIntOverflow, NullDereference, BufferOverflow,
 * UseAfterFree, DoubleFree, UninitializedRead, PointerAlignment,
 * PointerCompare, UnsignedIntOverflow) on top
 * of SymAbsAI abstract states, plus backward-compatible CLI helper functions.
 */
#pragma once

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace llvm {
class CallBase;
class raw_ostream;
} // namespace llvm

namespace z3 {
class solver;
} // namespace z3

namespace symabs_ai {
class AbstractValue;
class Analyzer;
class Fragment;
class FunctionContext;
class HeapRegionOracle;
class MemorySafetyState;
class InstructionSemantics;
class ValueMapping;

enum class PropertyKind {
  Assertion,
  DivisionByZero,
  ShiftOutOfBounds,
  SignedIntOverflow,
  NullDereference,
  BufferOverflow,
  UseAfterFree,
  DoubleFree,
  UninitializedRead,
  PointerAlignment,
  PointerCompare,
  UnsignedIntOverflow,
};

enum class PropertyVerdict {
  Safe,
  Warning,
  Error,
  Unreachable,
};

struct PropertyContextVerdict {
  PropertyVerdict verdict = PropertyVerdict::Warning;
  std::vector<std::string> callStack;
};

struct PropertyCheckFinding {
  PropertyKind kind = PropertyKind::Assertion;
  PropertyVerdict verdict = PropertyVerdict::Warning;
  const llvm::Function *function = nullptr;
  const llvm::BasicBlock *block = nullptr;
  const llvm::Instruction *instruction = nullptr;
  std::string detail;
  // Populated from the instruction's DILocation when debug information is
  // available. Keeping this detached from LLVM metadata makes JSON/SARIF
  // frontends independent of an LLVM context lifetime.
  std::string sourceFile;
  unsigned sourceLine = 0;
  unsigned sourceColumn = 0;
  std::vector<std::string> callStack;
  // Optional demand-driven context diagnosis verdicts (outer -> inner call stack).
  std::vector<PropertyContextVerdict> contextVerdicts;
  bool contextDiagnosisTruncated = false;
};

struct PropertyKindCounts {
  std::size_t safe = 0;
  std::size_t warning = 0;
  std::size_t error = 0;
  std::size_t unreachable = 0;

  std::size_t total() const { return safe + warning + error + unreachable; }
  std::size_t potentialViolations() const { return warning + error; }
};

struct PropertyCheckReport {
  std::vector<PropertyKind> properties;
  std::vector<PropertyCheckFinding> findings;
  std::map<PropertyKind, PropertyKindCounts> byProperty;
  PropertyKindCounts totals;

  void addFinding(PropertyCheckFinding finding);
  void print(llvm::raw_ostream &out, bool includeSafeAndUnreachable = false) const;
};

const char *propertyKindName(PropertyKind kind);
const char *propertyVerdictName(PropertyVerdict verdict);

/// Parse a comma-separated property spec string. Supported tokens:
///   assertion | assert | reachability
///   divzero | division-by-zero | dbz
///   shift | shiftoob | shift-oob
///   overflow | signed-overflow | soverflow
///   null | nullderef | null-deref
///   bof | buffer-overflow | bounds
///   memsafety (NullDereference, BufferOverflow)
///   memory-all (all memory/lifetime checks)
///   runtime (DivisionByZero, ShiftOutOfBounds, SignedIntOverflow,
///            NullDereference, BufferOverflow, UnsignedIntOverflow)
///   uoverflow (UnsignedIntOverflow)
///   all (the original six checks; use memory-all for the extended memory set)
bool parseSymAbsPropertySpecs(llvm::StringRef spec,
                              std::vector<PropertyKind> &out,
                              std::string &errorMsg);

using SymAbsCallAssumptionHook = std::function<void(
    const llvm::CallBase &, z3::solver &, InstructionSemantics &,
    const Fragment &, const ValueMapping &)>;

/// Strip pointer casts on \p CB's called operand and return the direct callee
/// function if resolvable, or nullptr for indirect/asm calls.
const llvm::Function *getDirectCalledFunction(const llvm::CallBase &CB);

/// Categories of declared C library memory/string/allocation calls checked by
/// property checkers for NullDereference / BufferOverflow / invalid free.
enum class LibcMemoryOpKind {
  None,
  MemcpyLike,
  Memset,
  Strcpy,
  Strncpy,
  Strcat,
  Strncat,
  Strlen,
  Strnlen,
  Strcmp,
  Strncmp,
  Strchr,
  Memchr,
  Strstr,
  Fgets,
  Fread,
  ReadFd,
  Snprintf,
  Atoi,
  Free,
  Realloc,
};

LibcMemoryOpKind classifyLibcMemoryOp(const llvm::CallBase &CB);
std::optional<uint64_t> getConstantCStringBytes(const llvm::Value *ptr);

struct FreeArgAnalysis {
  bool mayBeNonHeap = false;
  bool mayBeNull = false;
  bool onlyNonHeap = false;
  bool mayBeHeap = false;
  bool hasUnknownSource = false;
};

FreeArgAnalysis inspectFreeArgument(const llvm::Value *ptr);

/// Return true if executing \p CB may abort/halt execution or impose an
/// uncertain assumption so instructions/blocks after \p CB are no longer
/// guaranteed to be reached.
bool isCallBarriersMustReachability(const llvm::CallBase &CB);

/// Compute the set of basic blocks guaranteed to be executed on every concrete
/// invocation when starting from a single entry function (straight-line
/// unconditional blocks and straight-line unconditional direct callees before any
/// conditional branch, assumption, or unknown call). Used to distinguish
/// definite reachable errors (`Error`) from over-approximated conditional
/// warnings (`Warning`).
std::unordered_set<const llvm::BasicBlock *>
computeMustReachableBlocks(llvm::ArrayRef<const llvm::Function *> entryFunctions);

/// per-block checker: given an abstract state valid at entry to \p bb
/// (after PHIs, before non-PHI instructions), incrementally steps a Z3 solver
/// across \p bb and evaluates every requested property at each check site
/// before stepping that instruction's transition.
void checkBlockWithSymAbsState(
    const FunctionContext &fctx, llvm::BasicBlock *bb,
    const AbstractValue *entryState, llvm::ArrayRef<PropertyKind> properties,
    PropertyCheckReport &report,
    const SymAbsCallAssumptionHook &callAssumptionHook = {},
    bool blockMustReachable = false,
    const HeapRegionOracle *oracle = nullptr,
    const MemorySafetyState *memoryState = nullptr);

/// Run property checks over all basic blocks in \p targetFunc using
/// \p analyzer->at(&BB).
PropertyCheckReport checkFunctionProperties(
    Analyzer *analyzer, llvm::Function *targetFunc,
    llvm::ArrayRef<PropertyKind> properties,
    const HeapRegionOracle *oracle = nullptr);

} // namespace symabs_ai

/**
 * Runs the assertion violation check on the given function using the
 * provided analyzer state. Prints results to llvm::outs().
 * @param analyzer The SymAbsAI analyzer with computed abstract state.
 * @param targetFunc The function to check for assertion violations.
 * @returns A small non-negative number of potential violations; clamps large counts.
 */
int runAssertionCheck(symabs_ai::Analyzer *analyzer,
                      llvm::Function *targetFunc);

/**
 * Runs a memory-safety check (NullDereference + BufferOverflow) using Route-B
 * post-analysis queries on the analyzer state. Prints results to llvm::outs().
 * @param analyzer The SymAbsAI analyzer with computed abstract state.
 * @param targetFunc The function to check for memory-safety violations.
 * @returns A small non-negative number of potential violations; clamps large counts.
 */
int runMemSafetyCheck(symabs_ai::Analyzer *analyzer,
                      llvm::Function *targetFunc);
