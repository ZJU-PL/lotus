//===-- Verification/Plasma/Engine/Summarizers/LoopThresholds.h --------------------===//
//
// Extracts static integer threshold constants from an LLVM function (ICmp RHS/
// LHS constants +- 1, Switch case values, GEP/alloca bounds, and constant
// allocator byte sizes) to sharpen threshold widening and narrowing.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace lotus {
namespace plasma {

/// Collect sorted unique integer thresholds from \p blocks (e.g., a single WTO
/// loop component) for scoped threshold widening/narrowing without polluting
/// inner loops with unrelated module-wide constants.
template <typename BlockRange>
inline std::vector<int64_t>
collectLoopThresholdsForBlocks(const BlockRange &blocks,
                               const llvm::DataLayout *DL,
                               std::size_t maxCount = 16) {
  std::vector<int64_t> raw = {-1, 0, 1};
  auto pushWithNeighbors = [&](int64_t c, bool addNeighbors) {
    raw.push_back(c);
    if (addNeighbors) {
      if (c > std::numeric_limits<int64_t>::min())
        raw.push_back(c - 1);
      if (c < std::numeric_limits<int64_t>::max())
        raw.push_back(c + 1);
    }
  };
  auto pushConst = [&](const llvm::Value *v, bool addNeighbors) {
    const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
    if (!CI || CI->getBitWidth() > 64 || CI->getBitWidth() == 1)
      return;
    pushWithNeighbors(CI->getSExtValue(), addNeighbors);
  };

  for (const llvm::BasicBlock *BB : blocks) {
    if (!BB)
      continue;
    for (const llvm::Instruction &I : *BB) {
      if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        pushConst(Cmp->getOperand(0), /*addNeighbors=*/true);
        pushConst(Cmp->getOperand(1), /*addNeighbors=*/true);
      } else if (const auto *SW = llvm::dyn_cast<llvm::SwitchInst>(&I)) {
        unsigned added = 0;
        for (const auto &c : SW->cases()) {
          pushConst(c.getCaseValue(), /*addNeighbors=*/false);
          if (++added >= 8)
            break;
        }
      } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        if (const auto *AT =
                llvm::dyn_cast<llvm::ArrayType>(GEP->getSourceElementType())) {
          if (AT->getNumElements() <=
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            pushWithNeighbors(static_cast<int64_t>(AT->getNumElements()), true);
          }
        }
      } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        if (DL && AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
          const auto ts = DL->getTypeAllocSize(AI->getAllocatedType());
          if (!ts.isScalable() &&
              ts.getFixedSize() <=
                  static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) &&
              !AI->isArrayAllocation()) {
            pushWithNeighbors(static_cast<int64_t>(ts.getFixedSize()), true);
          }
        }
      }
    }
  }

  std::sort(raw.begin(), raw.end());
  raw.erase(std::unique(raw.begin(), raw.end()), raw.end());
  if (raw.size() > maxCount && maxCount >= 2) {
    std::vector<int64_t> kept;
    kept.reserve(maxCount);
    const auto zeroIt = std::lower_bound(raw.begin(), raw.end(), int64_t{0});
    const std::size_t zeroPos = static_cast<std::size_t>(zeroIt - raw.begin());
    const std::size_t negBudget = std::min<std::size_t>(zeroPos, maxCount / 4);
    const std::size_t startIdx = zeroPos - negBudget;
    const std::size_t endIdx = std::min(raw.size(), startIdx + maxCount - 2);
    kept.push_back(raw.front());
    for (std::size_t i = startIdx; i < endIdx; ++i)
      kept.push_back(raw[i]);
    kept.push_back(raw.back());
    std::sort(kept.begin(), kept.end());
    kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
    return kept;
  }
  return raw;
}

/// Collect sorted unique integer thresholds from \p F for threshold widening.
inline std::vector<int64_t> collectLoopThresholds(const llvm::Function &F,
                                                  std::size_t maxCount = 64) {
  std::vector<int64_t> raw = {-1, 0, 1};
  auto pushWithNeighbors = [&](int64_t c, bool addNeighbors) {
    raw.push_back(c);
    if (addNeighbors) {
      if (c > std::numeric_limits<int64_t>::min())
        raw.push_back(c - 1);
      if (c < std::numeric_limits<int64_t>::max())
        raw.push_back(c + 1);
    }
  };
  auto pushConst = [&](const llvm::Value *v, bool addNeighbors) {
    const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
    if (!CI || CI->getBitWidth() > 64)
      return;
    if (CI->getBitWidth() == 1)
      return;
    pushWithNeighbors(CI->getSExtValue(), addNeighbors);
  };

  const llvm::Module *M = F.getParent();
  const llvm::DataLayout *DL = M ? &M->getDataLayout() : nullptr;

  for (const llvm::BasicBlock &BB : F) {
    for (const llvm::Instruction &I : BB) {
      if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        pushConst(Cmp->getOperand(0), /*addNeighbors=*/true);
        pushConst(Cmp->getOperand(1), /*addNeighbors=*/true);
      } else if (const auto *SW = llvm::dyn_cast<llvm::SwitchInst>(&I)) {
        unsigned added = 0;
        for (const auto &c : SW->cases()) {
          pushConst(c.getCaseValue(), /*addNeighbors=*/false);
          if (++added >= 16)
            break;
        }
      } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        if (DL && AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
          const auto ts = DL->getTypeAllocSize(AI->getAllocatedType());
          if (!ts.isScalable() &&
              ts.getFixedSize() <=
                  static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            int64_t sz = static_cast<int64_t>(ts.getFixedSize());
            if (!AI->isArrayAllocation()) {
              pushWithNeighbors(sz, true);
            } else if (const auto *CI =
                           llvm::dyn_cast<llvm::ConstantInt>(AI->getArraySize());
                       CI && CI->getValue().isNonNegative() &&
                       CI->getValue().getActiveBits() <= 62) {
              const __int128 prod = static_cast<__int128>(sz) *
                                    static_cast<__int128>(CI->getZExtValue());
              if (prod <= std::numeric_limits<int64_t>::max())
                pushWithNeighbors(static_cast<int64_t>(prod), true);
            }
          }
        }
      } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        for (unsigned i = 0, e = GEP->getNumIndices(); i < e; ++i)
          pushConst(GEP->getOperand(1 + i), /*addNeighbors=*/false);
        if (const auto *AT =
                llvm::dyn_cast<llvm::ArrayType>(GEP->getSourceElementType())) {
          if (AT->getNumElements() <=
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            pushWithNeighbors(static_cast<int64_t>(AT->getNumElements()), true);
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        for (const llvm::Value *arg : CB->args()) {
          if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(arg)) {
            if (CI->getBitWidth() <= 64 && CI->getBitWidth() > 1 &&
                CI->getValue().isNonNegative() &&
                CI->getValue().getActiveBits() <= 30) {
              pushWithNeighbors(CI->getSExtValue(), /*addNeighbors=*/false);
            }
          }
        }
      }
      if (raw.size() >= maxCount * 4)
        break;
    }
    if (raw.size() >= maxCount * 4)
      break;
  }

  std::sort(raw.begin(), raw.end());
  raw.erase(std::unique(raw.begin(), raw.end()), raw.end());
  if (raw.size() > maxCount) {
    // Keep smallest-magnitude thresholds around [-maxCount/2, +maxCount/2]
    // plus extrema.
    std::vector<int64_t> kept;
    kept.reserve(maxCount);
    const auto zeroIt = std::lower_bound(raw.begin(), raw.end(), int64_t{0});
    const std::size_t zeroPos = static_cast<std::size_t>(zeroIt - raw.begin());
    const std::size_t negBudget = std::min<std::size_t>(zeroPos, maxCount / 4);
    const std::size_t startIdx = zeroPos - negBudget;
    const std::size_t endIdx = std::min(raw.size(), startIdx + maxCount - 2);
    kept.push_back(raw.front());
    for (std::size_t i = startIdx; i < endIdx; ++i)
      kept.push_back(raw[i]);
    kept.push_back(raw.back());
    std::sort(kept.begin(), kept.end());
    kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
    return kept;
  }
  return raw;
}

} // namespace plasma
} // namespace lotus
