/******************************************************************************
 * Copyright (c) 2023 Fabian Schiebel.
 * All rights reserved. This program and the accompanying materials are made
 * available under the terms of LICENSE.txt.
 *
 * Contributors:
 *     Fabian Schiebel and others
 *****************************************************************************/

#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include "Analysis/TypeHierarchy/DIBasedTypeHierarchyData.h"
#include "Analysis/TypeHierarchy/LLVMVFTable.h"
#include "Utils/LLVM/Demangle.h"

#include <cassert>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

namespace lotus {
using ClassType = DIBasedTypeHierarchy::ClassType;
using IdentifierMap = llvm::StringMap<size_t>;

static const llvm::DIType *stripTypedefs(const llvm::DIType *Type) {
  while (Type && Type->getTag() == llvm::dwarf::DW_TAG_typedef) {
    Type = llvm::cast<llvm::DIDerivedType>(Type)->getBaseType();
  }
  return Type;
}

static std::optional<size_t>
resolveTypeIndex(const llvm::DIType *Type,
                 const llvm::DenseMap<ClassType, size_t> &TypeToVertex,
                 const IdentifierMap &IdentifierToVertex) {
  Type = stripTypedefs(Type);
  if (!Type)
    return std::nullopt;

  auto PointerIt = TypeToVertex.find(Type);
  if (PointerIt != TypeToVertex.end())
    return PointerIt->second;

  const auto *Composite = llvm::dyn_cast<llvm::DICompositeType>(Type);
  if (!Composite || Composite->getIdentifier().empty())
    return std::nullopt;

  auto IdentifierIt = IdentifierToVertex.find(Composite->getIdentifier());
  if (IdentifierIt == IdentifierToVertex.end())
    return std::nullopt;
  return IdentifierIt->second;
}

static std::vector<std::vector<const llvm::Function *>>
buildVTables(const llvm::DebugInfoFinder &DIF,
             llvm::ArrayRef<const llvm::DICompositeType *> VertexTypes,
             const llvm::DenseMap<ClassType, size_t> &TypeToVertex,
             const IdentifierMap &IdentifierToVertex, const llvm::Module &M) {
  std::vector<std::vector<const llvm::Function *>> VT(VertexTypes.size());

  for (const auto *DIFun : DIF.subprograms()) {
    auto Virt = DIFun->getVirtuality();
    if (!Virt) {
      continue;
    }
    auto VIdx = DIFun->getVirtualIndex();
    auto *Parent = llvm::dyn_cast<llvm::DICompositeType>(DIFun->getScope());
    if (!Parent) {
      continue;
    }
    auto ParentIndex =
        resolveTypeIndex(Parent, TypeToVertex, IdentifierToVertex);
    if (!ParentIndex) [[unlikely]] {
      SPDLOG_WARN("Enclosing type '{}' of virtual function '{}' not found in "
                  "the current module",
                  Parent->getName().str(),
                  DemangleUtils::demangle(DIFun->getLinkageName().str()));

      continue;
    }

    const auto *Fun = M.getFunction(DIFun->getLinkageName());
    if (!Fun) {
      SPDLOG_WARN("Referenced virtual function '{}' (aka. {}) not declared in "
                  "the current module",
                  DemangleUtils::demangle(DIFun->getLinkageName().str()),
                  DIFun->getLinkageName().str());
      continue;
    }

    auto &VTable = VT[*ParentIndex];
    if (VTable.size() == VIdx) {
      VTable.push_back(Fun);
    } else {
      if (VTable.size() < VIdx) {
        VTable.resize(VIdx + 1);
      }
      VTable[VIdx] = Fun;
    }
  }
  return VT;
}

struct TypeGraph {
  std::vector<std::vector<uint32_t>> DerivedTypesOf;
};

static TypeGraph
buildTypeGraph(llvm::ArrayRef<const llvm::DICompositeType *> VertexTypes,
               const llvm::DenseMap<ClassType, size_t> &TypeToVertex,
               const IdentifierMap &IdentifierToVertex) {
  TypeGraph TG;
  TG.DerivedTypesOf.resize(VertexTypes.size());

  for (const auto *Composite : VertexTypes) {
    auto DerivedIt = TypeToVertex.find(Composite);
    if (DerivedIt == TypeToVertex.end()) {
      continue;
    }
    auto DerivedIdx = DerivedIt->second;

    for (const auto *Fld : Composite->getElements()) {
      const auto *Inheritenace = llvm::dyn_cast<llvm::DIDerivedType>(Fld);
      if (Inheritenace &&
          Inheritenace->getTag() == llvm::dwarf::DW_TAG_inheritance) {
        const auto *Base = Inheritenace->getBaseType();
        auto BaseIndex =
            resolveTypeIndex(Base, TypeToVertex, IdentifierToVertex);
        if (!BaseIndex) {
          SPDLOG_WARN("Base type '{}' of '{}' could not be resolved",
                      Base ? Base->getName().str() : "<null>",
                      Composite->getName().str());
          continue;
        }

        auto &Derived = TG.DerivedTypesOf[*BaseIndex];
        Derived.push_back(static_cast<uint32_t>(DerivedIdx));
      }
    }
  }

  // Deduplicate direct derived lists without O(D^2) scans while preserving
  // insertion order for small lists (and sorting only larger ones if needed).
  for (auto &Derived : TG.DerivedTypesOf) {
    if (Derived.size() <= 1)
      continue;
    llvm::SmallDenseSet<uint32_t, 8> Seen;
    size_t Write = 0;
    for (uint32_t Idx : Derived) {
      if (Seen.insert(Idx).second)
        Derived[Write++] = Idx;
    }
    Derived.resize(Write);
  }

  return TG;
}

static llvm::StringRef getCompositeTypeName(const llvm::DICompositeType *Ty) {
  auto Ident = Ty->getIdentifier();
  return Ident.empty() ? Ty->getName() : Ident;
}

DIBasedTypeHierarchy::DIBasedTypeHierarchy(const llvm::Module &M) {
  llvm::DebugInfoFinder DIF;
  DIF.processModule(M);
  initFromDebugInfo(M, DIF);
}

DIBasedTypeHierarchy::DIBasedTypeHierarchy(const llvm::Module &M,
                                           const llvm::DebugInfoFinder &DIF) {
  initFromDebugInfo(M, DIF);
}

void DIBasedTypeHierarchy::initFromDebugInfo(const llvm::Module &M,
                                             const llvm::DebugInfoFinder &DIF) {
  IdentifierMap IdentifierToVertex;
  {
    size_t NumTypes = DIF.type_count(); // upper bound
    TypeToVertex.reserve(NumTypes);
    VertexTypes.reserve(NumTypes);
    VertexClassTypes.reserve(NumTypes);
  }

  static constexpr llvm::dwarf::Tag DwarfTags[] = {
      llvm::dwarf::DW_TAG_class_type,
      llvm::dwarf::DW_TAG_structure_type,
      llvm::dwarf::DW_TAG_union_type,
  };

  for (const auto *Ty : DIF.types()) {
    if (const auto *Composite = llvm::dyn_cast<llvm::DICompositeType>(Ty)) {
      if (!llvm::is_contained(DwarfTags, Composite->getTag())) {
        continue;
      }
      auto Name = getCompositeTypeName(Composite);
      if (Name.empty())
        continue;

      size_t VertexIndex = VertexTypes.size();
      auto Identifier = Composite->getIdentifier();
      if (!Identifier.empty()) {
        auto Existing = IdentifierToVertex.find(Identifier);
        if (Existing != IdentifierToVertex.end()) {
          VertexIndex = Existing->second;
          const auto *Canonical = VertexTypes[VertexIndex];
          if (Canonical->isForwardDecl() && !Composite->isForwardDecl()) {
            VertexTypes[VertexIndex] = Composite;
            VertexClassTypes[VertexIndex] = Composite;
            NameToType[Name] = Composite;
          }
          TypeToVertex.try_emplace(Composite, VertexIndex);
          continue;
        }
      }

      VertexTypes.push_back(Composite);
      VertexClassTypes.push_back(Composite);
      TypeToVertex.try_emplace(Composite, VertexIndex);
      NameToType.try_emplace(Name, Composite);
      if (!Identifier.empty())
        IdentifierToVertex.try_emplace(Identifier, VertexIndex);
    }
  }

  auto VT = buildVTables(DIF, VertexTypes, TypeToVertex, IdentifierToVertex, M);
  VTables.assign(std::make_move_iterator(VT.begin()),
                 std::make_move_iterator(VT.end()));

  auto TG = buildTypeGraph(VertexTypes, TypeToVertex, IdentifierToVertex);
  DirectDerivedTypes = std::move(TG.DerivedTypesOf);
  ReachabilityCache.resize(VertexTypes.size());
  ReachabilityBits.resize(VertexTypes.size());
}

DIBasedTypeHierarchy::DIBasedTypeHierarchy(
    const llvm::Module *M, const DIBasedTypeHierarchyData &SerializedData)
    : HasExplicitReachability(true) {
  assert(M && "Cannot deserialize a type hierarchy without a module");
  if (auto Error = SerializedData.validate()) {
    llvm::report_fatal_error(
        llvm::Twine("Invalid serialized type hierarchy: ") +
        llvm::toString(std::move(Error)));
  }

  llvm::DebugInfoFinder DIF;
  DIF.processModule(*M);

  // Pre-index all DICompositeTypes in O(|DIF.types()|) instead of scanning all
  // types linearly per serialized vertex.
  llvm::StringMap<const llvm::DICompositeType *> ByIdentifier;
  llvm::StringMap<std::pair<const llvm::DICompositeType *, bool>> ByName;
  for (const auto *Type : DIF.types()) {
    const auto *DICT = llvm::dyn_cast<llvm::DICompositeType>(Type);
    if (!DICT)
      continue;
    auto Ident = DICT->getIdentifier();
    if (!Ident.empty()) {
      auto [It, Inserted] = ByIdentifier.try_emplace(Ident, DICT);
      if (!Inserted && It->second->isForwardDecl() && !DICT->isForwardDecl()) {
        It->second = DICT;
      }
    }
    auto Name = DICT->getName();
    if (!Name.empty() && Ident != Name) {
      auto [It, Inserted] = ByName.try_emplace(Name, std::make_pair(DICT, true));
      if (!Inserted) {
        It->second.first = DICT;
        It->second.second = false;
      }
    } else if (!Name.empty() && Ident.empty()) {
      auto [It, Inserted] = ByName.try_emplace(Name, std::make_pair(DICT, true));
      if (!Inserted) {
        It->second.first = DICT;
        It->second.second = false;
      }
    }
  }

  IdentifierMap IdentifierToVertex;
  VertexTypes.reserve(SerializedData.VertexTypes.size());
  VertexClassTypes.reserve(SerializedData.VertexTypes.size());
  TypeToVertex.reserve(SerializedData.VertexTypes.size());
  size_t Idx = 0;
  for (const auto &Curr : SerializedData.VertexTypes) {
    const llvm::DICompositeType *Ty = nullptr;
    if (auto It = ByIdentifier.find(Curr); It != ByIdentifier.end()) {
      Ty = It->second;
    } else if (auto It = ByName.find(Curr);
               It != ByName.end() && It->second.second) {
      Ty = It->second.first;
    } else {
      llvm::report_fatal_error(llvm::Twine("DIType doesn't exist: ") + Curr);
    }

    VertexTypes.push_back(Ty);
    VertexClassTypes.push_back(Ty);
    TypeToVertex.try_emplace(Ty, Idx);
    NameToType.try_emplace(Curr, Ty);
    if (!Ty->getIdentifier().empty())
      IdentifierToVertex.try_emplace(Ty->getIdentifier(), Idx);

    ++Idx;
  }

  auto TG = buildTypeGraph(VertexTypes, TypeToVertex, IdentifierToVertex);
  DirectDerivedTypes = std::move(TG.DerivedTypesOf);
  ReachabilityCache.resize(VertexTypes.size());
  ReachabilityBits.resize(VertexTypes.size());
  for (size_t TypeIndex = 0; TypeIndex < VertexTypes.size(); ++TypeIndex) {
    const auto &[Begin, End] = SerializedData.TransitiveDerivedIndex[TypeIndex];
    auto &Cached = ReachabilityCache[TypeIndex];
    Cached.reserve(End - Begin);
    llvm::BitVector Bits(VertexTypes.size());
    for (uint32_t HierarchyIndex = Begin; HierarchyIndex < End;
         ++HierarchyIndex) {
      uint32_t VertexIndex = SerializedData.Hierarchy[HierarchyIndex];
      Cached.push_back(VertexTypes[VertexIndex]);
      Bits.set(VertexIndex);
    }
    ReachabilityBits[TypeIndex].emplace(std::move(Bits));
  }

  for (const auto &Curr : SerializedData.VTables) {
    std::vector<const llvm::Function *> CurrVTable;

    CurrVTable.reserve(Curr.size());
    for (const auto &FuncName : Curr) {
      if (FuncName == LLVMVFTable::NullFunName) {
        CurrVTable.push_back(nullptr);
      } else {
        const auto *Function = M->getFunction(FuncName);
        if (!Function) {
          llvm::report_fatal_error(
              llvm::Twine("Serialized vtable function not found: ") + FuncName);
        }
        CurrVTable.push_back(Function);
      }
    }

    VTables.emplace_back(std::move(CurrVTable));
  }
}

const std::vector<ClassType> &
DIBasedTypeHierarchy::ensureReachability(size_t TypeIdx) const {
  assert(TypeIdx < VertexTypes.size());
  std::lock_guard<std::mutex> Lock(ReachabilityMutex);
  if (ReachabilityBits[TypeIdx])
    return ReachabilityCache[TypeIdx];

  llvm::BitVector Seen(VertexTypes.size());
  llvm::SmallVector<uint32_t> WorkList{static_cast<uint32_t>(TypeIdx)};
  auto &Cached = ReachabilityCache[TypeIdx];
  while (!WorkList.empty()) {
    uint32_t Current = WorkList.pop_back_val();
    if (Seen.test(Current))
      continue;

    if (Current != TypeIdx && ReachabilityBits[Current]) {
      const auto &ChildBits = *ReachabilityBits[Current];
      for (int SubIdx : ChildBits.set_bits()) {
        if (!Seen.test(SubIdx)) {
          Seen.set(SubIdx);
          Cached.push_back(VertexTypes[SubIdx]);
        }
      }
      continue;
    }

    Seen.set(Current);
    Cached.push_back(VertexTypes[Current]);
    WorkList.append(DirectDerivedTypes[Current].begin(),
                    DirectDerivedTypes[Current].end());
  }
  ReachabilityBits[TypeIdx].emplace(std::move(Seen));
  return Cached;
}

bool DIBasedTypeHierarchy::isSubType(ClassType BaseType,
                                     ClassType CandidateSubtype) const {
  auto BaseIt = TypeToVertex.find(BaseType);
  auto CandidateIt = TypeToVertex.find(CandidateSubtype);
  if (BaseIt == TypeToVertex.end() || CandidateIt == TypeToVertex.end())
    return false;

  const size_t BaseIdx = BaseIt->second;
  const size_t CandIdx = CandidateIt->second;
  if (!HasExplicitReachability && DirectDerivedTypes[BaseIdx].empty())
    return BaseIdx == CandIdx;

  ensureReachability(BaseIdx);
  return (*ReachabilityBits[BaseIdx])[CandIdx];
}

auto DIBasedTypeHierarchy::subTypesOf(size_t TypeIdx) const
    -> llvm::iterator_range<const ClassType *> {
  if (!HasExplicitReachability && DirectDerivedTypes[TypeIdx].empty()) {
    return {&VertexClassTypes[TypeIdx], &VertexClassTypes[TypeIdx] + 1};
  }
  const auto &Cached = ensureReachability(TypeIdx);
  return {Cached.data(), Cached.data() + Cached.size()};
}

auto DIBasedTypeHierarchy::subTypesOf(ClassType Ty) const
    -> llvm::iterator_range<const ClassType *> {
  auto It = TypeToVertex.find(Ty);
  if (It == TypeToVertex.end()) {
    static const ClassType Empty = nullptr;
    return {&Empty, &Empty};
  }

  return subTypesOf(It->second);
}

void DIBasedTypeHierarchy::print(llvm::raw_ostream &OS) const {
  {
    OS << "Type Hierarchy:\n";
    size_t TyIdx = 0;
    for (const auto *Ty : VertexTypes) {
      OS << Ty->getName() << " --> ";
      for (const auto *SubTy : llvm::drop_begin(subTypesOf(TyIdx))) {
        OS << SubTy->getName() << ' ';
      }
      ++TyIdx;
      OS << '\n';
    }
  }

  {
    size_t TyIdx = 0;
    OS << "VFTables:\n";

    for (const auto &VFT : VTables) {
      OS << "Virtual function table for: " << VertexTypes[TyIdx]->getName()
         << '\n';
      for (const auto *F : VFT) {
        OS << "\t-" << (F ? F->getName() : "<null>") << '\n';
      }
      ++TyIdx;
    }
  }
}

DIBasedTypeHierarchyData DIBasedTypeHierarchy::getTypeHierarchyData() const {
  DIBasedTypeHierarchyData Data;

  Data.VertexTypes.reserve(VertexTypes.size());

  for (const auto &Curr : VertexTypes) {
    Data.VertexTypes.push_back(getTypeName(Curr).str());
  }

  if (VertexTypes.size() > std::numeric_limits<uint32_t>::max()) {
    llvm::report_fatal_error("Type hierarchy is too large to serialize");
  }
  Data.TransitiveDerivedIndex.resize(VertexTypes.size());
  for (size_t TypeIndex = 0; TypeIndex < VertexTypes.size(); ++TypeIndex) {
    if (Data.Hierarchy.size() > std::numeric_limits<uint32_t>::max()) {
      llvm::report_fatal_error(
          "Type hierarchy closure is too large to serialize");
    }
    Data.TransitiveDerivedIndex[TypeIndex].first = Data.Hierarchy.size();
    if (!HasExplicitReachability && DirectDerivedTypes[TypeIndex].empty()) {
      Data.Hierarchy.push_back(static_cast<uint32_t>(TypeIndex));
    } else {
      for (ClassType Type : ensureReachability(TypeIndex)) {
        auto VertexIt = TypeToVertex.find(Type);
        assert(VertexIt != TypeToVertex.end());
        Data.Hierarchy.push_back(static_cast<uint32_t>(VertexIt->second));
      }
    }
    if (Data.Hierarchy.size() > std::numeric_limits<uint32_t>::max()) {
      llvm::report_fatal_error(
          "Type hierarchy closure is too large to serialize");
    }
    Data.TransitiveDerivedIndex[TypeIndex].second = Data.Hierarchy.size();
  }

  Data.VTables.reserve(VTables.size());
  for (const auto &Curr : VTables) {
    std::vector<std::string> CurrVTableAsString;
    CurrVTableAsString.reserve(Curr.size());

    for (const auto *Func : Curr) {
      if (Func) {
        CurrVTableAsString.push_back(Func->getName().str());
        continue;
      }
      CurrVTableAsString.emplace_back(LLVMVFTable::NullFunName);
    }

    Data.VTables.push_back(std::move(CurrVTableAsString));
  }

  return Data;
}

void DIBasedTypeHierarchy::printAsJson(llvm::raw_ostream &OS) const {
  DIBasedTypeHierarchyData Data = getTypeHierarchyData();
  Data.printAsJson(OS);
}

void DIBasedTypeHierarchy::printAsDot(llvm::raw_ostream &OS) const {
  OS << "digraph TypeHierarchy{\n";

  // add nodes
  for (size_t VertexIndex = 0; VertexIndex < VertexTypes.size();
       ++VertexIndex) {
    OS << VertexIndex << "[label=\"";
    OS.write_escaped(VertexTypes[VertexIndex]->getName()) << "\"];\n";
  }

  // add all edges

  for (size_t I = 0; I < DirectDerivedTypes.size(); ++I) {
    for (uint32_t SubType : DirectDerivedTypes[I])
      OS << I << " -> " << SubType << ";\n";
  }

  OS << "}\n";
}

} // namespace lotus
