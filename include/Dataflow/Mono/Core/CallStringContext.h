#pragma once

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <stdexcept>
#include <type_traits>

namespace mono {

template <typename N, unsigned K> class CallStringCTX {
protected:
  static constexpr unsigned KLimit = K;
  static constexpr unsigned InlineCapacity =
      (K == 0) ? 1u : (K <= 16u ? K : 8u);
  llvm::SmallVector<N, InlineCapacity> CallString;
  friend struct std::hash<mono::CallStringCTX<N, K>>;

public:
  CallStringCTX() = default;

  CallStringCTX(std::initializer_list<N> IList) : CallString(IList) {
    if (IList.size() > KLimit) {
      throw std::runtime_error(
          "initial call string length exceeds maximal length K");
    }
  }

  void push_back(N Stmt) { // NOLINT
    push_back_capped(Stmt, KLimit);
  }

  /// Append a call site while bounding call-string length to runtime cap \p Cap.
  void push_back_capped(N Stmt, unsigned Cap) { // NOLINT
    if (Cap == 0) {
      // K=0 → context-insensitive: discard the call site immediately.
      CallString.clear();
      return;
    }
    if (CallString.size() >= Cap) {
      if (Cap == 1 && CallString.size() == 1) {
        CallString.back() = Stmt;
        return;
      }
      const std::size_t Excess = CallString.size() - Cap + 1;
      CallString.erase(CallString.begin(),
                       CallString.begin() + static_cast<std::ptrdiff_t>(Excess));
    }
    CallString.push_back(Stmt);
  }

  /// Remove and return the last element of the call string.
  N pop_back() { // NOLINT
    assert(!CallString.empty() &&
           "CallStringCTX::pop_back() called on empty call string");
    if (!CallString.empty()) {
      N Stmt = CallString.back();
      CallString.pop_back();
      return Stmt;
    }
    return N{};
  }

  bool isEqual(const CallStringCTX &Rhs) const {
    return CallString == Rhs.CallString;
  }

  bool isDifferent(const CallStringCTX &Rhs) const { return !isEqual(Rhs); }

  friend bool operator==(const CallStringCTX &Lhs, const CallStringCTX &Rhs) {
    return Lhs.isEqual(Rhs);
  }

  friend bool operator!=(const CallStringCTX &Lhs, const CallStringCTX &Rhs) {
    return !Lhs.isEqual(Rhs);
  }

  friend bool operator<(const CallStringCTX &Lhs, const CallStringCTX &Rhs) {
    return std::lexicographical_compare(
        Lhs.CallString.begin(), Lhs.CallString.end(), Rhs.CallString.begin(),
        Rhs.CallString.end());
  }

  llvm::raw_ostream &print(llvm::raw_ostream &OS) const {
    OS << "Call string: [ ";
    bool First = true;
    for (auto C : CallString) {
      if (!First) {
        OS << " * ";
      }
      First = false;
      printElement(OS, C);
    }
    return OS << " ]";
  }

  bool empty() const { return CallString.empty(); }

  std::size_t size() const { return CallString.size(); }

private:
  template <typename T>
  static typename std::enable_if<
      std::is_pointer<T>::value &&
          std::is_base_of<llvm::Value,
                          typename std::remove_pointer<T>::type>::value,
      void>::type
  printElement(llvm::raw_ostream &OS, T V) {
    if (V != nullptr) {
      OS << *V;
    } else {
      OS << "<null>";
    }
  }

  template <typename T>
  static typename std::enable_if<
      !(std::is_pointer<T>::value &&
        std::is_base_of<llvm::Value,
                        typename std::remove_pointer<T>::type>::value),
      void>::type
  printElement(llvm::raw_ostream &OS, const T &) {
    OS << "<elem>";
  }
};

} // namespace mono

namespace std {

template <typename N, unsigned K> struct hash<mono::CallStringCTX<N, K>> {
  size_t operator()(const mono::CallStringCTX<N, K> &CS) const noexcept {
    size_t H = static_cast<size_t>(K) * 0x9e3779b97f4a7c15ULL;
    for (const auto &Elem : CS.CallString) {
      size_t V = std::hash<N>{}(Elem);
      V ^= (V >> 30);
      V *= 0xbf58476d1ce4e5b9ULL;
      V ^= (V >> 27);
      H ^= V + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2);
    }
    return H;
  }
};

} // namespace std

