// Unified API specifications loader for pointer, mod/ref, and related specs
// This component parses spec files (e.g., config/ptr.spec, config/modref.spec)
// into a structured representation consumable by different analyses.

#pragma once

// Avoid including LLVM headers in the public header to keep dependencies light.
namespace llvm {
class Function;
class Module;
} // namespace llvm

#include "Annotation/Detail/FastStringMap.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lotus {

// Operation kinds supported across specs
enum class SpecOpKind {
  Ignore,  // IGNORE / no effect
  Alloc,   // ALLOC
  Dealloc, // DEALLOC
  Copy,    // COPY
  Exit,    // EXIT
  Mod,     // MOD (modifies memory)
  Ref      // REF (reads/references memory)
};

// Qualifiers as found in specs (we preserve them as-is, but also expose
// well-known ones via accessors)
enum class QualifierKind {
  Value,  // V (value/pointer itself)
  Region, // R (pointee region)
  Data,   // D (data)
  Unknown // anything else (including NULL/STATIC handled via selector)
};

// Where a value comes from (e.g., return value or N-th argument)
enum class SelectorKind {
  Ret,      // Ret
  Arg,      // Arg<N>
  AfterArg, // AfterArg<N> (position after argument N)
  Static,   // STATIC (external static address)
  Null      // NULL (null pointer literal)
};

struct ValueSelector {
  SelectorKind kind;
  // index is used for Arg/AfterArg; ignored otherwise
  int index;
  bool isValid;
};

inline bool operator==(const ValueSelector &a, const ValueSelector &b) {
  return a.kind == b.kind && a.index == b.index && a.isValid == b.isValid;
}

struct CopyEffect {
  ValueSelector dst;
  QualifierKind dstQualifier;
  ValueSelector src;
  QualifierKind srcQualifier;
};

struct AllocEffect {
  // Optional argument index that influences allocation size (if provided by
  // spec)
  int sizeArgIndex = -1; // -1 if unspecified
  // -1: pointer return; otherwise write the allocation through this argument.
  // This is independent of the argument(s) describing allocation size.
  int destinationArgIndex = -1;
};

struct ModRefEffect {
  // For MOD/REF records in modref.spec
  SpecOpKind op; // Mod or Ref
  ValueSelector target;
  QualifierKind qualifier;
};

// All effects for a single function (aggregated from possibly multiple lines)
struct FunctionSpec {
  std::string functionName;
  bool isIgnored{false};
  bool isExit{false};
  bool isAllocator{false};
  bool isDeallocator{false};
  std::vector<AllocEffect> allocs; // may contain multiple variants
  std::vector<CopyEffect> copies;
  std::vector<ModRefEffect> modref; // entries from modref.spec

  // Optional resource and buffer contracts. Existing text specifications and
  // clients retain their current defaults.
  bool isMallocLike{false};
  bool isNewLike{false};
  bool isFreeLike{false};
  bool isDeleteLike{false};
  bool isReallocator{false};
  std::vector<int> allocationSizeArguments;
  std::vector<std::string> matchingDeallocators;
  bool acquiresResource{false};
  bool releasesResource{false};
  std::vector<std::string> pointerResourceReleases;
  std::vector<std::string> integerResourceReleases;
  int bufferAccessPattern{-1};
  bool mayReturnNegative{false};
  std::optional<bool> mayReturnNull;
  std::vector<unsigned> dereferencedArguments;
};

// APISpec contains specifications across all functions and ops loaded from one
// or more files. It also provides query helpers for consumers.
class APISpec {
public:
  APISpec() = default;
  APISpec(const APISpec &other);
  APISpec &operator=(const APISpec &other);
  APISpec(APISpec &&other) noexcept = default;
  APISpec &operator=(APISpec &&other) noexcept = default;

  // Load a spec file. Multiple files can be loaded; rules will be merged per
  // function. Later-loaded files can extend or override earlier state.
  // Returns true on success; false on I/O error (parsing continues
  // best-effort).
  bool loadFile(const std::string &path, std::string &errorMessage);

  // Convenience: load many files. Returns first error message if any.
  bool loadFiles(const std::vector<std::string> &paths,
                 std::string &errorMessage);
  bool loadJSONFile(const std::string &path, std::string &errorMessage);
  bool loadJSONString(llvm::StringRef content, std::string &errorMessage);

  // Expose raw map for advanced consumers
  const std::unordered_map<std::string, FunctionSpec> &all() const {
    return nameToSpec;
  }

  // Lookups by function (by name). If multiple overloads/mangled names exist,
  // pass the exact LLVM function name.
  const FunctionSpec *get(llvm::StringRef functionName) const {
    FunctionSpec *const *found = lookupIndex.findPtr(functionName);
    return found ? *found : nullptr;
  }

  // Queries
  bool isIgnored(llvm::StringRef functionName) const {
    const auto *s = get(functionName);
    return s && s->isIgnored;
  }
  bool isExitLike(llvm::StringRef functionName) const {
    const auto *s = get(functionName);
    return s && s->isExit;
  }
  bool isAllocatorLike(llvm::StringRef functionName) const {
    const auto *s = get(functionName);
    return s && s->isAllocator;
  }
  bool isDeallocatorLike(llvm::StringRef functionName) const {
    const auto *s = get(functionName);
    return s && s->isDeallocator;
  }

  // Returns copy effects for function or empty vector if none/unknown.
  std::vector<CopyEffect> getCopies(llvm::StringRef functionName) const;

  // Returns mod/ref effects for function or empty vector if none/unknown.
  std::vector<ModRefEffect> getModRefs(llvm::StringRef functionName) const;

  // Insert or replace a fully constructed FunctionSpec. Useful for custom
  // specs provided by analyses at runtime (e.g., command-line overrides).
  void addOrReplaceSpec(const FunctionSpec &spec);

private:
  std::unordered_map<std::string, FunctionSpec> nameToSpec;
  annotation::detail::BorrowedStringMap<FunctionSpec *> lookupIndex;

  FunctionSpec &getOrCreateSpec(llvm::StringRef name);
  void rebuildLookupIndex();

  // Parsing helpers
  static bool parseLine(llvm::StringRef line, llvm::StringRef &outFunc,
                        SpecOpKind &outOp,
                        llvm::SmallVectorImpl<llvm::StringRef> &outTokens);

  static ValueSelector parseSelector(llvm::StringRef token);
  static QualifierKind parseQualifier(llvm::StringRef token);

  void applyAlloc(FunctionSpec &spec,
                  const llvm::SmallVectorImpl<llvm::StringRef> &tokens);
  // Returns false (and emits a warning) if tokens are malformed.
  bool applyCopy(FunctionSpec &spec,
                 const llvm::SmallVectorImpl<llvm::StringRef> &tokens);
  void applyIgnore(FunctionSpec &spec);
  void applyDealloc(FunctionSpec &spec);
  void applyExit(FunctionSpec &spec);
  // Returns false (and emits a warning) if tokens are malformed.
  bool applyModRef(FunctionSpec &spec, SpecOpKind op,
                   const llvm::SmallVectorImpl<llvm::StringRef> &tokens);
};

// Utility helpers
inline bool isValueQualifier(QualifierKind q) {
  return q == QualifierKind::Value;
}
inline bool isRegionQualifier(QualifierKind q) {
  return q == QualifierKind::Region;
}
inline bool isDataQualifier(QualifierKind q) {
  return q == QualifierKind::Data;
}

} // namespace lotus
