//===-- SeaDsaRegions.h - Typed memory interfaces for PLASMA -----*- C++
//-*-===//
#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"

#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace llvm {
class CallBase;
class Function;
class Value;
} // namespace llvm

namespace symabs_ai {
class HeapRegionOracle;
}

namespace lotus::plasma {

/// Typed view of an existing SeaDSA solution. The module, oracle and AA
/// must outlive the view. No Crab/CLAM IR or runtime is required.
class SeaDsaRegions {
public:
  enum class Kind { Untyped, Bool, Integer, Pointer };
  enum class Effect { ReadOnly, Modified, New };

  struct Field {
    symabs_ai::RegionKey key; // Object-relative key; id 0 means unresolved.
    uint64_t objectId = 0;    // Same abstract SeaDSA node, not must-alias.
    unsigned offset = 0;      // SeaDSA field offset (may be folded).
    Kind kind = Kind::Untyped;
    unsigned bitWidth = 0;
    bool isSequence = false;
    bool isCyclic = false;
    bool isHeap = false;
    const llvm::Value *singleton = nullptr;

    bool typed() const { return kind != Kind::Untyped; }
    bool compatibleWith(const Field &other) const {
      return !typed() || !other.typed() ||
             (kind == other.kind && bitWidth == other.bitWidth);
    }
  };

  struct FunctionInterface {
    bool complete = false;
    std::vector<Field> readOnly, modified, fresh;
    // Includes local objects in addition to the interface regions.
    std::vector<std::vector<Field>> equivalenceClasses;
  };

  struct Binding {
    Field formal, actual;
    Effect effect = Effect::ReadOnly;
    // A type conflict at any direct call disables the slot at every call.
    // Retain the slot for conservative invalidation of affected memory.
    bool compatible = false;
  };

  /// Every CI call in the same graph has the same global input and output
  /// bindings. Keep that prefix once, and store just the local suffix in each
  /// signature. Indexing and iteration see the concatenated range.
  struct Bindings {
    llvm::ArrayRef<Binding> globals;
    std::vector<Binding> local;
    std::size_t size() const { return globals.size() + local.size(); }
    bool empty() const { return !size(); }
    const Binding &operator[](std::size_t i) const {
      return i < globals.size() ? globals[i] : local[i - globals.size()];
    }
    const Binding &front() const { return (*this)[0]; }
    auto begin() const {
      return llvm::concat<const Binding>(globals, local).begin();
    }
    auto end() const {
      return llvm::concat<const Binding>(globals, local).end();
    }
  };

  struct BindingIndex {
    using Index = std::unordered_map<uint32_t, std::vector<std::size_t>>;
    const Index *globals = nullptr;
    Index local;
    llvm::ArrayRef<std::size_t> lookup(uint32_t id) const {
      auto it = local.find(id);
      if (it != local.end())
        return it->second;
      if (globals) {
        auto g = globals->find(id);
        if (g != globals->end())
          return g->second;
      }
      return {};
    }
    bool count(uint32_t id) const { return !lookup(id).empty(); }
  };

  struct CallInterface {
    const llvm::Function *callee = nullptr;
    bool complete = false;
    Bindings bindings;
    BindingIndex byActual, byFormal;
  };

  explicit SeaDsaRegions(const symabs_ai::HeapRegionOracle &oracle);
  ~SeaDsaRegions();
  SeaDsaRegions(const SeaDsaRegions &) = delete;
  SeaDsaRegions &operator=(const SeaDsaRegions &) = delete;

  const FunctionInterface *function(const llvm::Function &fn) const;
  const CallInterface *call(const llvm::CallBase &cb) const;
  const Field *field(const llvm::Function &fn, const llvm::Value &ptr) const;
  const Field *field(const symabs_ai::RegionKey &key) const;

  /// Other canonical regions potentially representing the same underlying
  /// object. May-alias only: never use this as a strong update premise.
  llvm::ArrayRef<uint32_t> equivalentRegions(uint32_t regionId) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace lotus::plasma
