#pragma once

#include "llvm/ADT/ArrayRef.h"

#include <cstdint>
#include <memory>
#include <unordered_map>

namespace llvm {
class DominatorTree;
class Function;
class Instruction;
class Value;
} // namespace llvm

namespace lotus::plasma::detail {

class INativeBlockStateStepper;

/// CLAM-style size/offset ghosts, reconstructed on demand at uncertain
/// accesses. Only CFG facts are cached; proofs depend on the current state.
class ReferenceBounds {
public:
  ReferenceBounds();
  ~ReferenceBounds();

  bool provesInBounds(const llvm::Instruction &access, const llvm::Value *ptr,
                      uint64_t fixedBytes, const llvm::Value *dynamicBytes,
                      const INativeBlockStateStepper &stepper,
                      llvm::ArrayRef<const llvm::Function *> entries);

private:
  std::unordered_map<const llvm::Function *,
                     std::unique_ptr<llvm::DominatorTree>>
      dominators_;
};

} // namespace lotus::plasma::detail
