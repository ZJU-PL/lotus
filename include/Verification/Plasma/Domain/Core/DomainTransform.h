//===-- Verification/Plasma/Domain/Core/DomainTransform.h ---------*- C++ -*-===//
//
// Shared validation and Crab/IKOS-style variable transformation helpers
// (`forget`, `project`, `rename`, `expand`, `minimize`) across Plasma domains.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/Value.h"

#include <map>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {
namespace domain_transform {

template <typename D, typename = void> struct HasForgetVar : std::false_type {};
template <typename D>
struct HasForgetVar<
    D, std::void_t<decltype(std::declval<const D &>().forget(
           std::declval<typename D::State>(),
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasForgetVars : std::false_type {};
template <typename D>
struct HasForgetVars<
    D, std::void_t<decltype(std::declval<const D &>().forget(
           std::declval<typename D::State>(),
           std::declval<const std::vector<const llvm::Value *> &>()))>>
    : std::true_type {};

template <typename D, typename = void> struct HasProject : std::false_type {};
template <typename D>
struct HasProject<
    D, std::void_t<decltype(std::declval<const D &>().project(
           std::declval<typename D::State>(),
           std::declval<const std::set<const llvm::Value *> &>()))>>
    : std::true_type {};

template <typename D, typename = void> struct HasRename : std::false_type {};
template <typename D>
struct HasRename<
    D,
    std::void_t<decltype(std::declval<const D &>().rename(
        std::declval<typename D::State>(),
        std::declval<const std::map<const llvm::Value *, const llvm::Value *> &>()))>>
    : std::true_type {};

template <typename D, typename = void> struct HasExpand : std::false_type {};
template <typename D>
struct HasExpand<
    D, std::void_t<decltype(std::declval<const D &>().expand(
           std::declval<typename D::State>(),
           std::declval<const llvm::Value *>(),
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename D, typename = void> struct HasMinimize : std::false_type {};
template <typename D>
struct HasMinimize<
    D, std::void_t<decltype(std::declval<const D &>().minimize(
           std::declval<typename D::State>()))>> : std::true_type {};

/// Validate Crab-style injective variable renaming (`from -> to`) preserving
/// LLVM Value types.
inline void validateVariableRenaming(
    const std::map<const llvm::Value *, const llvm::Value *> &names,
    bool allowPointers = true) {
  std::set<const llvm::Value *> targets;
  for (const auto &entry : names) {
    if (!entry.first || !entry.second ||
        llvm::isa<llvm::Constant>(entry.first) ||
        llvm::isa<llvm::Constant>(entry.second) ||
        entry.first->getType() != entry.second->getType() ||
        (!entry.first->getType()->isIntegerTy() &&
         (!allowPointers || !entry.first->getType()->isPointerTy())) ||
        !targets.insert(entry.second).second) {
      throw std::invalid_argument(
          "Variable renaming must be injective and preserve types");
    }
  }
}

/// Validate Crab-style `expand(var, newVar)` operands: `newVar` must be a
/// non-constant variable matching `var`'s type.
inline void validateExpandPair(const llvm::Value *var,
                               const llvm::Value *newVar,
                               bool allowPointers = true) {
  if (!var || !newVar || llvm::isa<llvm::Constant>(newVar) ||
      var->getType() != newVar->getType() ||
      (!var->getType()->isIntegerTy() &&
       (!allowPointers || !var->getType()->isPointerTy()))) {
    throw std::invalid_argument(
        "Variable expansion target must be a variable with matching type");
  }
}

/// Prune explicit Top entries from an associative map when IsTopFn(val) holds.
template <typename MapT, typename IsTopFn>
inline void pruneExplicitTop(MapT &m, IsTopFn isTop) {
  if constexpr (std::is_void_v<decltype(m.erase(m.begin()))>) {
    std::vector<typename MapT::key_type> dead;
    for (const auto &entry : m) {
      if (isTop(entry.second))
        dead.push_back(entry.first);
    }
    for (const auto &k : dead)
      m.erase(k);
  } else {
    for (auto it = m.begin(); it != m.end();) {
      if (isTop(it->second))
        it = m.erase(it);
      else
        ++it;
    }
  }
}

} // namespace domain_transform
} // namespace plasma
} // namespace lotus
