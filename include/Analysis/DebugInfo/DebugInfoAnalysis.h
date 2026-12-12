/** @file DebugInfoAnalysis.h @brief Debug info analysis for improving bug reports with source-location information. */
// Use debug info to better report bugs, e.g., line number, function name, etc.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringMap.h>

namespace llvm {
    class Instruction;
    class Value;
    class Function;
    class Module;
    class ModuleSlotTracker;
    class MDNode;
    class PHINode;
    class Type;
    class StructType;
    class DIType;
} // namespace llvm

class DebugInfoAnalysis {
public:
    DebugInfoAnalysis();
    ~DebugInfoAnalysis();

    // Get source location information (file:line:col)
    std::string getSourceLocation(const llvm::Instruction *I);

    // Get function name from debug info or LLVM IR (with C++ demangling)
    std::string getFunctionName(const llvm::Instruction *I);

    std::string getDeclaredFunctionName(const llvm::Function *F);
    uint64_t getBinaryAddress(const llvm::Value *V);
    int getPhiOperandSourceLine(const llvm::PHINode *Phi, const llvm::Value *Operand);
    std::string getIRString(const llvm::Value *V);
    bool hasVariableDebugName(const llvm::Value *V);
    void registerFieldName(llvm::Type *type, int64_t offset, const std::string &name);
    std::string getFieldName(llvm::Type *type, int64_t offset, int recursiveDepth = 0);

    // Get variable name from debug info or LLVM IR (with C++ demangling)
    std::string getVariableName(const llvm::Value *V);

    // Get type name as string
    std::string getTypeName(const llvm::Value *V);

    // Get source file path for a value
    std::string getSourceFile(const llvm::Value *V);

    // Get source line number
    int getSourceLine(const llvm::Value *V);

    // Get source column number
    int getSourceColumn(const llvm::Value *V);

    // Get the actual source code statement for an instruction.
    // Returns empty string if source file is not accessible.
    std::string getSourceCodeStatement(const llvm::Instruction *I);

    // Pre-populate the variable-name cache for all debug intrinsics in F.
    // Call this once per function to make subsequent getVariableName() O(1).
    void collectMetadata(const llvm::Function *F);

    // Return the MDNode (DILocalVariable) that describes V, or nullptr.
    // Searches F if provided, otherwise uses V's parent function.
    llvm::MDNode *findVarInfoMDNode(const llvm::Value *V,
                                    const llvm::Function *F = nullptr);

private:
    // Cache for source file contents (filename -> lines).
    // Shared across all instances; guarded by sourceFileCacheMutex in the .cpp.
    // Bounded to MAX_CACHE_FILES entries to limit memory usage.
    static std::map<std::string, std::vector<std::string>> sourceFileCache;

    // Helper: Read a source file into cache
    static bool loadSourceFile(const std::string& filepath);

    // Helper: Find the actual path to a source file
    static std::string findSourceFile(const std::string& filename);

    // Cache for variable names, function names, type names, and rendered IR strings
    llvm::DenseMap<const llvm::Value*, std::string> varNameCache;
    llvm::DenseMap<const llvm::Value*, std::string> fallbackDbgVarNameCache;
    llvm::DenseMap<const llvm::Value*, llvm::MDNode*> varInfoMDNodeCache;
    llvm::DenseSet<const llvm::Function*> scannedDbgVarFunctions;
    llvm::DenseSet<const llvm::DIType*> visitedDITypes;
    llvm::DenseMap<const llvm::Function*, std::string> funcNameCache;
    llvm::DenseMap<const llvm::Function*, std::string> declaredFuncNameCache;
    llvm::DenseMap<const llvm::Type*, std::string> typeNameCache;
    llvm::DenseMap<const llvm::Value*, std::string> irStringCache;
    llvm::DenseMap<std::pair<llvm::Type *, int64_t>, std::string> fieldNameCache;
    llvm::StringMap<std::vector<std::string>> compositeFieldNames;

    struct CachedStructLayout {
        llvm::SmallVector<uint64_t, 8> prefixOffsets;
        uint64_t totalSize = 0;
    };
    llvm::DenseMap<const llvm::StructType *, CachedStructLayout> structLayoutCache;
    llvm::DenseMap<const llvm::Type *, uint64_t> typeSizeCache;
    uint64_t cachedLayoutPointerWidth = 64;

    llvm::DenseMap<const llvm::Module *,
                   std::unique_ptr<llvm::ModuleSlotTracker>>
        moduleSlotTrackers;
    uint64_t pointerWidth = 64;
    void scanDbgVarFunction(const llvm::Function *F);
    void collectTypeMetadata(const llvm::Function *F);
    uint64_t getPackedTypeSizeInBits(const llvm::Type *T);
    const CachedStructLayout &getCachedStructLayout(const llvm::StructType *ST);

    // Internal recursive implementation of getVariableName with a depth guard
    std::string getVariableName(const llvm::Value *V, unsigned recursionDepth);
};
