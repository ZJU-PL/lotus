#include "Analysis/DebugInfo/UniqueIR/UniqueIRVerifier.h"

#include "Analysis/DebugInfo/UniqueIR/UniqueIRReader.h"

#include <llvm/ADT/DenseSet.h>
#include <llvm/IR/InstIterator.h>

namespace lotus {
namespace {

struct FastIDSet {
  llvm::DenseSet<UniqueIRID> ids;
  bool hasEmptySentinel = false;
  bool hasTombstoneSentinel = false;

  bool insert(UniqueIRID id) {
    using Info = llvm::DenseMapInfo<UniqueIRID>;
    if (id == Info::getEmptyKey()) {
      if (hasEmptySentinel)
        return false;
      hasEmptySentinel = true;
      return true;
    }
    if (id == Info::getTombstoneKey()) {
      if (hasTombstoneSentinel)
        return false;
      hasTombstoneSentinel = true;
      return true;
    }
    return ids.insert(id).second;
  }
};

} // namespace

bool UniqueIRVerifier::verify(const llvm::Module &module,
                              LoopInfoProvider get_loop_info) const {
  if (!UniqueIRReader::getModuleID(&module)) {
    return false;
  }

  const auto &context = module.getContext();
  const unsigned fnKind = context.getMDKindID(UniqueIRConstants::FunctionID);
  const unsigned bbKind = context.getMDKindID(UniqueIRConstants::BasicBlockID);
  const unsigned instKind =
      context.getMDKindID(UniqueIRConstants::InstructionID);

  FastIDSet function_ids;
  FastIDSet basic_block_ids;
  FastIDSet instruction_ids;
  FastIDSet loop_ids;

  for (const auto &function : module) {
    auto function_id = UniqueIRReader::getFunctionID(&function, fnKind);
    if (!function_id || !function_ids.insert(*function_id)) {
      return false;
    }

    for (const auto &basic_block : function) {
      auto basic_block_id =
          UniqueIRReader::getBasicBlockID(&basic_block, bbKind);
      if (!basic_block_id || !basic_block_ids.insert(*basic_block_id)) {
        return false;
      }
      for (const auto &instruction : basic_block) {
        auto instruction_id =
            UniqueIRReader::getInstructionID(&instruction, instKind);
        if (!instruction_id || !instruction_ids.insert(*instruction_id)) {
          return false;
        }
      }
    }

    if (get_loop_info && !function.empty()) {
      auto &mutable_fn = const_cast<llvm::Function &>(function);
      if (auto *loop_info = get_loop_info(mutable_fn)) {
        for (auto *loop : loop_info->getLoopsInPreorder()) {
          auto loop_id = UniqueIRReader::getLoopID(loop);
          if (!loop_id || !loop_ids.insert(*loop_id)) {
            return false;
          }
        }
      }
    }
  }

  return true;
}

} // namespace lotus
