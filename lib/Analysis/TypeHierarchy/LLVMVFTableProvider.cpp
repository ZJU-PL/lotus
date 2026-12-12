#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"
#include "Analysis/TypeHierarchy/LLVMVFTable.h"
#include "Utils/LLVM/Demangle.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Demangle/Demangle.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Casting.h"

namespace lotus {

static constexpr llvm::StringLiteral TSPrefixDemang = "typeinfo name for ";
static constexpr llvm::StringLiteral VTablePrefixDemang = "vtable for ";
static constexpr llvm::StringLiteral VTablePrefix = "_ZTV";
static constexpr llvm::StringLiteral TSPrefix = "_ZTS";

static std::string getTypeName(const llvm::DIType *DITy) {
  auto TypeName = [DITy] {
    if (const auto *CompTy = llvm::dyn_cast<llvm::DICompositeType>(DITy)) {
      if (auto Ident = CompTy->getIdentifier(); !Ident.empty()) {
        return llvm::demangle(Ident.str());
      }
    }
    return DITy->getName().str();
  }();

  if (llvm::StringRef(TypeName).startswith(TSPrefixDemang)) {
    TypeName.erase(0, TSPrefixDemang.size());
  }

  return TypeName;
}

static void insertVirtualFunctions(
    llvm::DenseMap<const llvm::DIType *, llvm::SmallVector<LLVMVFTable, 2>>
        &Into,
    const llvm::DIType *Type, const llvm::GlobalVariable *VTableGlobal) {
  if (!VTableGlobal || !VTableGlobal->hasInitializer()) {
    return;
  }

  if (const auto *VT = llvm::dyn_cast<llvm::ConstantStruct>(
          VTableGlobal->getInitializer())) {
    auto NumElems = VT->getNumOperands();
    auto &Vec = Into[Type];
    Vec.clear();
    Vec.reserve(NumElems);
    for (uint32_t I = 0; I != NumElems; ++I) {
      Vec.emplace_back(LLVMVFTable::getVFVectorFromIRVTable(*VT, I));
    }
  }
}

static void getBasesOfVirt(
    llvm::SmallDenseMap<const llvm::DIType *, llvm::SmallDenseSet<uint32_t>>
        &Into,
    const llvm::DICompositeType *VirtTy,
    llvm::SmallPtrSetImpl<const llvm::DICompositeType *> &Active,
    uint32_t CurrIdx = 0) {
  Into[VirtTy].insert(CurrIdx);
  if (!Active.insert(VirtTy).second) {
    return;
  }
  for (const auto *Elem : VirtTy->getElements()) {
    const auto *Inher = llvm::dyn_cast<llvm::DIDerivedType>(Elem);
    if (!Inher) {
      break;
    }
    if (Inher->getTag() != llvm::dwarf::DW_TAG_inheritance) {
      continue;
    }

    const auto *BaseClass =
        llvm::dyn_cast<llvm::DICompositeType>(Inher->getBaseType());
    if (!BaseClass || !BaseClass->getVTableHolder()) {
      continue;
    }
    getBasesOfVirt(Into, BaseClass, Active, CurrIdx);
    CurrIdx++;
  }
  Active.erase(VirtTy);
}

LLVMVFTableProvider::LLVMVFTableProvider(const llvm::Module &Mod) {
  llvm::DebugInfoFinder DIF;
  DIF.processModule(Mod);
  initFromDebugInfo(Mod, DIF);
}

LLVMVFTableProvider::LLVMVFTableProvider(const llvm::Module &Mod,
                                         const llvm::DebugInfoFinder &DIF) {
  initFromDebugInfo(Mod, DIF);
}

void LLVMVFTableProvider::initFromDebugInfo(const llvm::Module &Mod,
                                            const llvm::DebugInfoFinder &DIF) {
  for (const auto &Glob : Mod.globals()) {
    llvm::StringRef Name = Glob.getName();
    if (isVTable(Name)) {
      if (Name.startswith(VTablePrefix)) {
        MangledSuffixTVMap.try_emplace(Name.drop_front(VTablePrefix.size()),
                                       &Glob);
      }
      auto Demang = llvm::demangle(Name.str());
      auto ClearName = removeVTablePrefix(Demang);
      ClearNameTVMap.try_emplace(ClearName, &Glob);
    }
  }

  const bool HasAnyVTables = !ClearNameTVMap.empty();
  for (const auto *Ty : DIF.types()) {
    if (const auto *CompTy = llvm::dyn_cast<llvm::DICompositeType>(Ty)) {
      if (CompTy->getTag() == llvm::dwarf::DW_TAG_class_type ||
          CompTy->getTag() == llvm::dwarf::DW_TAG_structure_type) {
        if (HasAnyVTables) {
          const llvm::GlobalVariable *GV = getVFTableGlobal(CompTy);
          insertVirtualFunctions(TypeVFTMap, CompTy, GV);
        }

        if (CompTy->getVTableHolder()) {
          auto &BaseTys = BasesOfVirt[CompTy];
          llvm::SmallPtrSet<const llvm::DICompositeType *, 8> Active;
          getBasesOfVirt(BaseTys, CompTy, Active);
        }
      }
    }
  }
}

bool LLVMVFTableProvider::hasVFTable(const llvm::DIType *Type) const {
  auto It = TypeVFTMap.find(Type);
  return It != TypeVFTMap.end() && !It->second.empty();
}

const LLVMVFTable *
LLVMVFTableProvider::getVFTableOrNull(const llvm::DIType *Type,
                                      uint32_t Index) const {
  auto It = TypeVFTMap.find(Type);
  if (It == TypeVFTMap.end() || Index >= It->second.size()) {
    return nullptr;
  }
  return &It->second[Index];
}

const llvm::GlobalVariable *
LLVMVFTableProvider::getVFTableGlobal(const llvm::DIType *Type) const {
  if (ClearNameTVMap.empty() || !Type) {
    return nullptr;
  }
  if (const auto *CompTy = llvm::dyn_cast<llvm::DICompositeType>(Type)) {
    llvm::StringRef Ident = CompTy->getIdentifier();
    if (Ident.startswith(TSPrefix)) {
      auto It = MangledSuffixTVMap.find(Ident.drop_front(TSPrefix.size()));
      if (It != MangledSuffixTVMap.end()) {
        return It->second;
      }
    }
  }
  auto Name = getTypeName(Type);
  return getVFTableGlobal(Name);
}

const llvm::GlobalVariable *
LLVMVFTableProvider::getVFTableGlobal(llvm::StringRef ClearTypeName) const {
  if (auto It = ClearNameTVMap.find(ClearTypeName);
      It != ClearNameTVMap.end()) {
    return It->second;
  }
  return nullptr;
}

static const llvm::SmallDenseSet<uint32_t> &getDefaultIndices() {
  static const llvm::SmallDenseSet<uint32_t> DefaultIndices = {0};
  return DefaultIndices;
}

const llvm::SmallDenseSet<uint32_t> &
LLVMVFTableProvider::getVTableIndexInHierarchy(
    const llvm::DIType *DerivedType, const llvm::DIType *BaseType) const {
  auto OuterIt = BasesOfVirt.find(DerivedType);
  if (OuterIt == BasesOfVirt.end()) {
    return getDefaultIndices();
  }

  auto InnerIt = OuterIt->second.find(BaseType);
  if (InnerIt == OuterIt->second.end()) {
    return getDefaultIndices();
  }

  return InnerIt->second;
}

llvm::StringRef
LLVMVFTableProvider::removeVTablePrefix(llvm::StringRef GlobName) noexcept {
  if (GlobName.startswith(VTablePrefixDemang)) {
    return GlobName.drop_front(VTablePrefixDemang.size());
  }
  if (GlobName.startswith(VTablePrefix)) {
    return GlobName.drop_front(VTablePrefix.size());
  }
  return GlobName;
}

bool LLVMVFTableProvider::isVTable(llvm::StringRef MangledVarName) {
  if (MangledVarName.startswith(VTablePrefix) ||
      MangledVarName.startswith(VTablePrefixDemang)) {
    return true;
  }
  if (!MangledVarName.startswith("_Z") && !MangledVarName.startswith("?") &&
      !MangledVarName.startswith("___Z")) {
    return false;
  }
  auto Demang = llvm::demangle(MangledVarName.str());
  return llvm::StringRef(Demang).startswith(VTablePrefixDemang);
}

} // namespace lotus
