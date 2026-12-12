#include "Analysis/DebugInfo/UniqueIR/IDToValueMapper.h"

#include "Analysis/DebugInfo/UniqueIR/UniqueIRReader.h"

#include <llvm/ADT/DenseSet.h>

namespace lotus {
namespace {

struct FastLookupSet {
  llvm::DenseSet<UniqueIRID> ids;
  bool hasEmptySentinel = false;
  bool hasTombstoneSentinel = false;

  explicit FastLookupSet(const std::set<UniqueIRID> &source) {
    using Info = llvm::DenseMapInfo<UniqueIRID>;
    ids.reserve(source.size());
    for (UniqueIRID id : source) {
      if (id == Info::getEmptyKey()) {
        hasEmptySentinel = true;
      } else if (id == Info::getTombstoneKey()) {
        hasTombstoneSentinel = true;
      } else {
        ids.insert(id);
      }
    }
  }

  bool contains(UniqueIRID id) const {
    using Info = llvm::DenseMapInfo<UniqueIRID>;
    if (id == Info::getEmptyKey())
      return hasEmptySentinel;
    if (id == Info::getTombstoneKey())
      return hasTombstoneSentinel;
    return ids.contains(id);
  }
};

} // namespace

IDToInstructionMapper::IDToInstructionMapper(llvm::Module &module)
    : module_(module) {}

std::unique_ptr<std::map<UniqueIRID, llvm::Instruction *>>
IDToInstructionMapper::idToValueMap(const std::set<UniqueIRID> &ids) const {
  auto mapping = std::make_unique<std::map<UniqueIRID, llvm::Instruction *>>();
  if (ids.empty()) {
    return mapping;
  }
  const unsigned instKind =
      module_.getContext().getMDKindID(UniqueIRConstants::InstructionID);
  const FastLookupSet wanted(ids);
  const size_t targetSize = ids.size();

  for (auto &function : module_) {
    for (auto &basic_block : function) {
      for (auto &instruction : basic_block) {
        auto id = UniqueIRReader::getInstructionID(&instruction, instKind);
        if (id && wanted.contains(*id)) {
          mapping->emplace(*id, &instruction);
          if (mapping->size() == targetSize) {
            return mapping;
          }
        }
      }
    }
  }
  return mapping;
}

IDToFunctionMapper::IDToFunctionMapper(llvm::Module &module) : module_(module) {}

std::unique_ptr<std::map<UniqueIRID, llvm::Function *>>
IDToFunctionMapper::idToValueMap(const std::set<UniqueIRID> &ids) const {
  auto mapping = std::make_unique<std::map<UniqueIRID, llvm::Function *>>();
  if (ids.empty()) {
    return mapping;
  }
  const unsigned fnKind =
      module_.getContext().getMDKindID(UniqueIRConstants::FunctionID);
  const FastLookupSet wanted(ids);
  const size_t targetSize = ids.size();

  for (auto &function : module_) {
    auto id = UniqueIRReader::getFunctionID(&function, fnKind);
    if (id && wanted.contains(*id)) {
      mapping->emplace(*id, &function);
      if (mapping->size() == targetSize) {
        return mapping;
      }
    }
  }
  return mapping;
}

} // namespace lotus
