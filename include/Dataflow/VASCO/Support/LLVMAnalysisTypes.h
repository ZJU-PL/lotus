#pragma once

#include <llvm/IR/Argument.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Value.h>

#include <cstddef>
#include <functional>
#include <map>
#include <utility>

namespace vasco {
namespace llvmir {

enum class Sign {
  Top,
  Negative,
  Zero,
  Positive,
  Bottom,
};

inline Sign meetSigns(Sign LHS, Sign RHS) {
  if (LHS == RHS) {
    return LHS;
  }
  if (LHS == Sign::Top) {
    return RHS;
  }
  if (RHS == Sign::Top) {
    return LHS;
  }
  return Sign::Bottom;
}

inline Sign negateSign(Sign Value) {
  switch (Value) {
  case Sign::Negative:
    return Sign::Positive;
  case Sign::Positive:
    return Sign::Negative;
  case Sign::Zero:
    return Sign::Zero;
  case Sign::Top:
    return Sign::Top;
  case Sign::Bottom:
    return Sign::Bottom;
  }
  return Sign::Bottom;
}

inline Sign plusSigns(Sign LHS, Sign RHS) {
  if (LHS == Sign::Top) {
    return RHS;
  }
  if (RHS == Sign::Top) {
    return LHS;
  }
  if (LHS == Sign::Bottom || RHS == Sign::Bottom) {
    return Sign::Bottom;
  }
  if (LHS == Sign::Zero) {
    return RHS;
  }
  if (RHS == Sign::Zero) {
    return LHS;
  }
  if (LHS == RHS) {
    return LHS;
  }
  return Sign::Bottom;
}

inline Sign multiplySigns(Sign LHS, Sign RHS) {
  if (LHS == Sign::Top) {
    return RHS == Sign::Zero ? Sign::Zero : Sign::Top;
  }
  if (RHS == Sign::Top) {
    return LHS == Sign::Zero ? Sign::Zero : Sign::Top;
  }
  if (LHS == Sign::Bottom || RHS == Sign::Bottom) {
    return Sign::Bottom;
  }
  if (LHS == Sign::Zero || RHS == Sign::Zero) {
    return Sign::Zero;
  }
  return LHS == RHS ? Sign::Positive : Sign::Negative;
}

struct ValueKey {
  const llvm::Value *Value = nullptr;
  bool IsReturnValue = false;

  static ValueKey forValue(const llvm::Value *TrackedValue) {
    return ValueKey{TrackedValue, false};
  }

  static ValueKey returnValue() { return ValueKey{nullptr, true}; }

  std::size_t hash() const noexcept {
    const std::size_t PtrHash = std::hash<const llvm::Value *>{}(Value);
    return IsReturnValue ? (PtrHash ^ static_cast<std::size_t>(0x9e3779b97f4a7c15ULL))
                         : PtrHash;
  }

  bool operator<(const ValueKey &Other) const {
    if (IsReturnValue != Other.IsReturnValue) {
      return IsReturnValue < Other.IsReturnValue;
    }
    return Value < Other.Value;
  }

  bool operator==(const ValueKey &Other) const {
    return IsReturnValue == Other.IsReturnValue && Value == Other.Value;
  }
};

template <typename T> using FlowMap = std::map<ValueKey, T>;

template <typename T, typename MeetFn>
inline FlowMap<T> meetFlowMaps(const FlowMap<T> &LHS, const FlowMap<T> &RHS,
                               MeetFn &&Meet) {
  if (LHS.empty()) {
    return RHS;
  }
  if (RHS.empty()) {
    return LHS;
  }

  const FlowMap<T> *Larger = &LHS;
  const FlowMap<T> *Smaller = &RHS;
  if (LHS.size() < RHS.size()) {
    Larger = &RHS;
    Smaller = &LHS;
  }

  FlowMap<T> Result = *Larger;
  if (Smaller->size() * 4 < Result.size()) {
    for (const auto &Entry : *Smaller) {
      auto [It, Inserted] = Result.try_emplace(Entry.first, Entry.second);
      if (!Inserted) {
        It->second = Meet(It->second, Entry.second);
      }
    }
    return Result;
  }

  auto DstIt = Result.begin();
  for (const auto &Entry : *Smaller) {
    while (DstIt != Result.end() && DstIt->first < Entry.first) {
      ++DstIt;
    }
    if (DstIt != Result.end() && DstIt->first == Entry.first) {
      DstIt->second = Meet(DstIt->second, Entry.second);
      ++DstIt;
    } else {
      DstIt = Result.emplace_hint(DstIt, Entry.first, Entry.second);
      ++DstIt;
    }
  }
  return Result;
}

inline const llvm::Value *stripCasts(const llvm::Value *Value) {
  auto *Current = Value;
  while (auto *Cast = llvm::dyn_cast<llvm::CastInst>(Current)) {
    Current = Cast->getOperand(0);
  }
  return Current;
}

} // namespace llvmir
} // namespace vasco
