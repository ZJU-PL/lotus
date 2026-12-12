#include "Analysis/DebugInfo/DebugInfoAnalysis.h"

#include <algorithm>
#include <functional>

#include <llvm/ADT/SmallVector.h>
#include <llvm/Demangle/Demangle.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/ModuleSlotTracker.h>
#include <llvm/Support/raw_ostream.h>

std::string
DebugInfoAnalysis::getDeclaredFunctionName(const llvm::Function *F) {
  if (!F)
    return {};
  auto it = declaredFuncNameCache.find(F);
  if (it != declaredFuncNameCache.end())
    return it->second;

  std::string result;
  if (auto *subprogram = F->getSubprogram()) {
    if (!subprogram->getName().empty()) {
      result = subprogram->getName().str();
    }
  }
  if (result.empty()) {
    result = llvm::demangle(F->getName().str());
  }
  declaredFuncNameCache.try_emplace(F, result);
  return result;
}

uint64_t DebugInfoAnalysis::getBinaryAddress(const llvm::Value *V) {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(V);
  auto *metadata = instruction ? instruction->getMetadata("asm") : nullptr;
  if (!metadata || metadata->getNumOperands() == 0)
    return 0;
  auto *constant =
      llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(metadata->getOperand(0));
  auto *integer = constant
                      ? llvm::dyn_cast<llvm::ConstantInt>(constant->getValue())
                      : nullptr;
  return integer ? integer->getValue().getLimitedValue() : 0;
}

int DebugInfoAnalysis::getPhiOperandSourceLine(const llvm::PHINode *Phi,
                                               const llvm::Value *Operand) {
  if (!Phi)
    return 0;
  auto *locations = Phi->getMetadata("phi.dbg");

  // Collect DbgValueInst users of Operand once via ValueAsMetadata so we avoid
  // scanning entire incoming/entry basic blocks when Operand has no dbg.value.
  llvm::SmallVector<const llvm::DbgValueInst *, 4> dbgValues;
  bool checkedVAM = false;
  auto ensureDbgValues = [&]() {
    if (checkedVAM)
      return;
    checkedVAM = true;
    if (!Operand)
      return;
    if (auto *VAM =
            llvm::ValueAsMetadata::getIfExists(const_cast<llvm::Value *>(Operand))) {
      if (auto *MDV = llvm::MetadataAsValue::getIfExists(Operand->getContext(), VAM)) {
        for (const auto *U : MDV->users()) {
          if (const auto *DVI = llvm::dyn_cast<llvm::DbgValueInst>(U)) {
            if (DVI->getValue() == Operand && DVI->getDebugLoc()) {
              dbgValues.push_back(DVI);
            }
          }
        }
      }
    }
  };

  auto findLocation = [&](const llvm::BasicBlock &block) -> int {
    ensureDbgValues();
    if (dbgValues.empty())
      return 0;
    const llvm::DbgValueInst *singleMatch = nullptr;
    unsigned matchCount = 0;
    for (const auto *DVI : dbgValues) {
      if (DVI->getParent() == &block) {
        singleMatch = DVI;
        if (++matchCount > 1)
          break;
      }
    }
    if (matchCount == 0)
      return 0;
    if (matchCount == 1)
      return static_cast<int>(singleMatch->getDebugLoc().getLine());
    // Multiple dbg.value intrinsics in the same block: scan block to preserve
    // first-in-block order.
    for (const auto &instruction : block)
      if (auto *debug = llvm::dyn_cast<llvm::DbgValueInst>(&instruction))
        if (debug->getValue() == Operand && debug->getDebugLoc())
          return static_cast<int>(debug->getDebugLoc().getLine());
    return 0;
  };

  for (unsigned index = 0; index < Phi->getNumIncomingValues(); ++index) {
    if (Phi->getIncomingValue(index) != Operand)
      continue;
    if (locations && index < locations->getNumOperands())
      if (auto *location = llvm::dyn_cast_or_null<llvm::DILocation>(
              locations->getOperand(index)))
        return static_cast<int>(location->getLine());
    if (int line = findLocation(*Phi->getIncomingBlock(index)))
      return line;
    if (Phi->getParent()) {
      if (const auto *F = Phi->getFunction(); F && !F->empty()) {
        if (int line = findLocation(F->getEntryBlock()))
          return line;
      }
    }
  }
  return 0;
}

std::string DebugInfoAnalysis::getIRString(const llvm::Value *V) {
  if (!V)
    return {};
  const bool cacheable =
      !llvm::isa<llvm::Instruction>(V) ||
      llvm::cast<llvm::Instruction>(V)->getParent() != nullptr;
  if (cacheable) {
    auto it = irStringCache.find(V);
    if (it != irStringCache.end())
      return it->second;
  }
  const llvm::Module *M = nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V)) {
    F = I->getParent() ? I->getFunction() : nullptr;
    M = F ? F->getParent() : nullptr;
  } else if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V)) {
    F = Arg->getParent();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V)) {
    F = BB->getParent();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *GV = llvm::dyn_cast<llvm::GlobalValue>(V)) {
    M = GV->getParent();
  }

  std::string text;
  llvm::raw_string_ostream output(text);
  if (M) {
    auto &tracker = moduleSlotTrackers[M];
    if (!tracker)
      tracker = std::make_unique<llvm::ModuleSlotTracker>(M, false);
    if (F)
      tracker->incorporateFunction(*F);
    if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V)) {
      // Format instructions directly using the incorporated ModuleSlotTracker
      // rather than V->print(), which constructs llvm::AssemblyWriter and
      // scans every GlobalObject / Comdat / StructType in M on every call.
      output << "  ";
      if (!I->getType()->isVoidTy()) {
        I->printAsOperand(output, false, *tracker);
        output << " = ";
      }
      output << I->getOpcodeName();
      if (const auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(I)) {
        output << ' ' << llvm::CmpInst::getPredicateName(ICmp->getPredicate());
      } else if (const auto *FCmp = llvm::dyn_cast<llvm::FCmpInst>(I)) {
        output << ' ' << llvm::CmpInst::getPredicateName(FCmp->getPredicate());
      }
      output << ' ';
      I->getType()->print(output);
      for (unsigned i = 0, e = I->getNumOperands(); i < e; ++i) {
        output << (i == 0 ? " " : ", ");
        const llvm::Value *Op = I->getOperand(i);
        if (!Op) {
          output << "<null>";
          continue;
        }
        Op->getType()->print(output);
        output << ' ';
        if (llvm::isa<llvm::Constant>(Op) ||
            llvm::isa<llvm::MetadataAsValue>(Op)) {
          Op->printAsOperand(output, false,
                             static_cast<const llvm::Module *>(nullptr));
        } else {
          Op->printAsOperand(output, false, *tracker);
        }
      }
    } else {
      V->print(output, *tracker);
    }
  } else {
    V->print(output);
  }
  std::string rendered = output.str();
  if (cacheable)
    irStringCache.try_emplace(V, rendered);
  return rendered;
}

bool DebugInfoAnalysis::hasVariableDebugName(const llvm::Value *V) {
  return V && findVarInfoMDNode(V) != nullptr;
}

void DebugInfoAnalysis::collectTypeMetadata(const llvm::Function *F) {
  if (!F)
    return;
  pointerWidth = F->getParent()->getDataLayout().getPointerSizeInBits();
  std::function<void(const llvm::DIType *)> collect =
      [&](const llvm::DIType *type) {
        if (!type || !visitedDITypes.insert(type).second)
          return;
        if (auto *derived = llvm::dyn_cast<llvm::DIDerivedType>(type))
          collect(derived->getBaseType());
        if (auto *composite = llvm::dyn_cast<llvm::DICompositeType>(type)) {
          std::vector<std::string> names;
          const auto elements = composite->getElements();
          names.reserve(elements.size());
          for (auto *element : elements)
            if (auto *field = llvm::dyn_cast<llvm::DIType>(element)) {
              names.push_back(field->getName().str());
              collect(field);
            }
          if (!composite->getName().empty())
            compositeFieldNames[composite->getName()] = std::move(names);
        }
      };
  for (const auto &block : *F)
    for (const auto &instruction : block)
      if (auto *debug =
              llvm::dyn_cast<llvm::DbgVariableIntrinsic>(&instruction))
        if (auto *variable = debug->getVariable())
          collect(variable->getType());
}

uint64_t DebugInfoAnalysis::getPackedTypeSizeInBits(const llvm::Type *T) {
  if (cachedLayoutPointerWidth != pointerWidth) {
    structLayoutCache.clear();
    typeSizeCache.clear();
    cachedLayoutPointerWidth = pointerWidth;
  }
  if (T->isPointerTy())
    return pointerWidth;
  if (auto *ST = llvm::dyn_cast<llvm::StructType>(T)) {
    return getCachedStructLayout(ST).totalSize;
  }
  if (auto *AT = llvm::dyn_cast<llvm::ArrayType>(T)) {
    auto it = typeSizeCache.find(T);
    if (it != typeSizeCache.end())
      return it->second;
    const uint64_t sz =
        AT->getNumElements() * getPackedTypeSizeInBits(AT->getElementType());
    typeSizeCache.try_emplace(T, sz);
    return sz;
  }
  if (auto *VT = llvm::dyn_cast<llvm::FixedVectorType>(T)) {
    return VT->getNumElements() * getPackedTypeSizeInBits(VT->getElementType());
  }
  if (T->isVectorTy())
    return 0;
  return T->getPrimitiveSizeInBits().getFixedValue();
}

const DebugInfoAnalysis::CachedStructLayout &
DebugInfoAnalysis::getCachedStructLayout(const llvm::StructType *ST) {
  if (cachedLayoutPointerWidth != pointerWidth) {
    structLayoutCache.clear();
    typeSizeCache.clear();
    cachedLayoutPointerWidth = pointerWidth;
  }
  auto it = structLayoutCache.find(ST);
  if (it != structLayoutCache.end())
    return it->second;

  CachedStructLayout layout;
  const unsigned numElems = ST->getNumElements();
  layout.prefixOffsets.reserve(numElems + 1);
  uint64_t cur = 0;
  layout.prefixOffsets.push_back(0);
  for (unsigned i = 0; i < numElems; ++i) {
    cur += getPackedTypeSizeInBits(ST->getElementType(i));
    layout.prefixOffsets.push_back(cur);
  }
  layout.totalSize = cur;
  auto [insertedIt, _] = structLayoutCache.try_emplace(ST, std::move(layout));
  return insertedIt->second;
}

void DebugInfoAnalysis::registerFieldName(llvm::Type *type, int64_t offset,
                                          const std::string &name) {
  fieldNameCache[{type, offset}] = name;
}

std::string DebugInfoAnalysis::getFieldName(llvm::Type *type, int64_t offset,
                                            int recursiveDepth) {
  const int64_t originalOffset = offset;
  auto found = fieldNameCache.find({type, originalOffset});
  if (found != fieldNameCache.end())
    return found->second;
  auto *structure = llvm::dyn_cast<llvm::StructType>(type);
  if (!structure)
    return "!" + std::to_string(offset / 8);
  if (structure->isOpaque())
    return "!(opq)" + std::to_string(offset);
  if (structure->getNumElements() == 0)
    return "!(ob)" + std::to_string(offset);
  if (offset < 0)
    return "!" + std::to_string(offset / 8);

  const CachedStructLayout &layout = getCachedStructLayout(structure);
  const uint64_t uoffset = static_cast<uint64_t>(offset);
  unsigned index = 0;
  if (uoffset >= layout.totalSize) {
    index = structure->getNumElements() - 1;
  } else {
    const auto &offsets = layout.prefixOffsets;
    auto lb = std::lower_bound(offsets.begin(), offsets.end(), uoffset);
    if (lb != offsets.end() && *lb == uoffset) {
      index = static_cast<unsigned>(lb - offsets.begin());
    } else if (lb != offsets.begin()) {
      index = static_cast<unsigned>((lb - offsets.begin()) - 1);
    }
    if (index >= structure->getNumElements())
      index = structure->getNumElements() - 1;
  }
  std::string name;
  if (structure->hasName()) {
    llvm::StringRef typeName = structure->getName();
    if (!typeName.consume_front("struct."))
      typeName.consume_front("class.");
    auto names = compositeFieldNames.find(typeName);
    if (names != compositeFieldNames.end() && index < names->second.size())
      name = names->second[index];
  }
  if (name.empty())
    name = "!" + std::to_string(offset / 8);
  offset -= static_cast<int64_t>(layout.prefixOffsets[index]);
  if ((offset > 0 || recursiveDepth != 0) &&
      structure->getElementType(index)->isStructTy())
    name += "." + getFieldName(structure->getElementType(index), offset,
                               recursiveDepth == -1 ? -1 : recursiveDepth - 1);
  if (recursiveDepth == 0)
    fieldNameCache.try_emplace(std::make_pair(type, originalOffset), name);
  return name;
}
