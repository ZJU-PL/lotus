/** @file DIBasedTypeHierarchy.h @brief Debug-info-based type hierarchy
 * analysis. */
/******************************************************************************
 * Copyright (c) 2023 Fabian Schiebel.
 * All rights reserved. This program and the accompanying materials are made
 * available under the terms of LICENSE.txt.
 *
 * Contributors:
 *     Fabian Schiebel and others
 *****************************************************************************/

#pragma once

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/Support/Casting.h"

#include "Analysis/TypeHierarchy/DIBasedTypeHierarchyData.h"
#include "Analysis/TypeHierarchy/LLVMVFTable.h"
#include "Analysis/TypeHierarchy/TypeHierarchy.h"

#include <deque>
#include <mutex>
#include <optional>

namespace llvm {
class DebugInfoFinder;
class Module;
} // namespace llvm

namespace lotus {

/// \brief Represents the type hierarchy of the target program.
///
/// \note This class only works, if the target program's IR was generated with
/// debug information. Pass `-g` to the compiler to achieve this.
class DIBasedTypeHierarchy
    : public TypeHierarchy<const llvm::DIType *, const llvm::Function *> {
public:
  using ClassType = const llvm::DIType *;
  using f_t = const llvm::Function *;

  static constexpr const char *StructPrefix = "struct.";
  static constexpr const char *ClassPrefix = "class.";
  static constexpr const char *VTablePrefix = "_ZTV";
  static constexpr const char *VTablePrefixDemang = "vtable for ";
  static constexpr const char *PureVirtualCallName = "__cxa_pure_virtual";

  /// \brief Creates a type hierarchy based on an intermediate representation
  /// database.
  /// \param[in] M The LLVM Module of which the type hierarchy will be based
  /// upon. This MUST contain debug information for the algorithm to work!
  explicit DIBasedTypeHierarchy(const llvm::Module &M);

  /// \brief Creates a type hierarchy using a pre-populated DebugInfoFinder.
  explicit DIBasedTypeHierarchy(const llvm::Module &M,
                                const llvm::DebugInfoFinder &DIF);

  /// \brief Loads an already computed type hierarchy.
  /// \param[in] M The LLVM Module of the type hierarchy.
  /// \param[in] SerializedData The already existing type hierarchy, given by
  /// the appropiate class DIBasedTypeHierarchyData, which contains all
  /// neccesary information.
  explicit DIBasedTypeHierarchy(const llvm::Module *M,
                                const DIBasedTypeHierarchyData &SerializedData);
  ~DIBasedTypeHierarchy() override = default;

  __attribute__((warn_unused_result)) bool
  hasType(ClassType Type) const override {
    return TypeToVertex.count(Type);
  }

  __attribute__((warn_unused_result)) bool
  isSubType(ClassType BaseType, ClassType CandidateSubtype) const override;

  __attribute__((warn_unused_result)) std::set<ClassType>
  getSubTypes(ClassType Type) const override {
    const auto &Range = subTypesOf(Type);
    return {Range.begin(), Range.end()};
  }

  /// A more efficient version of getSubTypes()
  __attribute__((warn_unused_result)) llvm::iterator_range<const ClassType *>
  subTypesOf(ClassType Ty) const;

  __attribute__((warn_unused_result)) std::optional<ClassType>
  getType(llvm::StringRef TypeName) const noexcept override {
    auto It = NameToType.find(TypeName);
    if (It != NameToType.end()) {
      return It->second;
    }
    return std::nullopt;
  }

  __attribute__((warn_unused_result)) std::vector<ClassType>
  getAllTypes() const override {
    return {VertexTypes.begin(), VertexTypes.end()};
  }

  __attribute__((warn_unused_result)) const auto &
  getAllVTables() const noexcept {
    return VTables;
  }

  __attribute__((warn_unused_result)) static llvm::StringRef
  typeName(ClassType Type) {
    if (const auto *CompTy = llvm::dyn_cast<llvm::DICompositeType>(Type)) {
      auto Ident = CompTy->getIdentifier();
      return Ident.empty() ? CompTy->getName() : Ident;
    }
    return Type->getName();
  }

  __attribute__((warn_unused_result)) llvm::StringRef
  getTypeName(ClassType Type) const override {
    return typeName(Type);
  }

  __attribute__((warn_unused_result)) size_t size() const noexcept override {
    return VertexTypes.size();
  }
  __attribute__((warn_unused_result)) bool empty() const noexcept override {
    return VertexTypes.empty();
  }

  void print(llvm::raw_ostream &OS = llvm::outs()) const override;

  /// \brief Prints the class hierarchy to an ostream in dot format.
  /// \param OS outputstream
  void printAsDot(llvm::raw_ostream &OS = llvm::outs()) const;

  /// \brief Prints the class hierarchy to an ostream in JSON format.
  /// \param OS outputstream
  void printAsJson(llvm::raw_ostream &OS = llvm::outs()) const override;

private:
  void initFromDebugInfo(const llvm::Module &M,
                         const llvm::DebugInfoFinder &DIF);
  __attribute__((warn_unused_result)) DIBasedTypeHierarchyData
  getTypeHierarchyData() const;
  __attribute__((warn_unused_result)) llvm::iterator_range<const ClassType *>
  subTypesOf(size_t TypeIdx) const;
  const std::vector<ClassType> &ensureReachability(size_t TypeIdx) const;

  // ---

  llvm::StringMap<ClassType> NameToType;
  // Multiple declaration/definition metadata nodes may map to one canonical
  // vertex when they share a non-empty ODR identifier.
  llvm::DenseMap<ClassType, size_t> TypeToVertex;
  // The class types we care about ("VertexProperties")
  std::vector<const llvm::DICompositeType *> VertexTypes;
  // Same pointers typed as ClassType for O(1) lock-free leaf subTypesOf().
  std::vector<ClassType> VertexClassTypes;
  // Direct inheritance graph. Transitive descendants are computed and cached
  // only for roots that are actually queried.
  std::vector<std::vector<uint32_t>> DirectDerivedTypes;
  mutable std::vector<std::vector<ClassType>> ReachabilityCache;
  mutable std::vector<std::optional<llvm::BitVector>> ReachabilityBits;
  mutable std::mutex ReachabilityMutex;
  bool HasExplicitReachability = false;

  // The VTables of the polymorphic types in the TH. default-constructed if not
  // exists
  std::deque<LLVMVFTable> VTables;
};
} // namespace lotus

