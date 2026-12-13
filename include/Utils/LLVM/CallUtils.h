#pragma once

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Statepoint.h"

#include <cstdlib>
#include <vector>

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/Demangle/Demangle.h>
#include <llvm/IR/Operator.h>

namespace lotus {
namespace llvm_utils {

/// Recognize the implicit object parameter and C++ member declarations.
inline bool isClassMemberFunction(const llvm::Function &function) {
  if (function.arg_empty())
    return false;
  const auto &first = *function.arg_begin();
  if (first.getName() == "this")
    return true;
  if (!function.isDeclaration() || !first.getType()->isPointerTy())
    return false;
  auto *pointer = llvm::cast<llvm::PointerType>(first.getType());
  if (pointer->isOpaque())
    return false;
  auto *structure =
      llvm::dyn_cast<llvm::StructType>(pointer->getPointerElementType());
  if (!structure || structure->isLiteral() ||
      !structure->getName().startswith("class."))
    return false;
  const llvm::StringRef rawName = function.getName();
  if (!rawName.startswith("_Z") && !rawName.startswith("__Z") &&
      !rawName.startswith("___Z") && !rawName.startswith("____Z") &&
      !rawName.startswith("?")) {
    const size_t parameter = rawName.find('(');
    return rawName.slice(0, parameter).contains("::");
  }
  std::string name = llvm::demangle(rawName.str());
  const size_t parameter = name.find('(');
  return llvm::StringRef(name).slice(0, parameter).contains("::");
}

inline int virtualCallIndex(const llvm::CallBase *call) {
  if (!call)
    return -1;
  auto *function = llvm::dyn_cast<llvm::LoadInst>(call->getCalledOperand());
  if (!function || !function->getName().startswith("vfn"))
    return -1;
  auto *entry =
      llvm::dyn_cast<llvm::GetElementPtrInst>(function->getPointerOperand());
  if (!entry || entry->getNumIndices() != 1)
    return -1;
  auto *table = llvm::dyn_cast<llvm::LoadInst>(entry->getPointerOperand());
  auto *index = llvm::dyn_cast<llvm::ConstantInt>(entry->getOperand(1));
  if (!table || !table->getName().startswith("vtable") || !index)
    return -1;
  if (!llvm::isa<llvm::BitCastInst>(table->getPointerOperand()))
    return -1;
  return static_cast<int>(index->getSExtValue());
}
inline bool isVirtualCall(const llvm::CallBase *call) {
  return virtualCallIndex(call) >= 0;
}
inline bool isThisPointer(const llvm::Value *value) {
  auto *argument = llvm::dyn_cast_or_null<llvm::Argument>(value);
  return argument && argument->getArgNo() == 0 &&
         isClassMemberFunction(*argument->getParent());
}
inline int getArgumentIndex(const llvm::CallBase *call,
                            const llvm::Value *value) {
  for (unsigned index = 0; index < call->arg_size(); ++index)
    if (call->getArgOperand(index) == value)
      return static_cast<int>(index);
  return -1;
}
inline llvm::Argument *getParameterAt(llvm::Function *function, int index) {
  return function && index >= 0 &&
                 static_cast<unsigned>(index) < function->arg_size()
             ? function->getArg(index)
             : nullptr;
}

namespace detail {
inline bool hasItaniumManglePrefix(llvm::StringRef name) noexcept {
  return name.startswith("_Z") || name.startswith("___Z") ||
         name.startswith("__Z") || name.startswith("____Z");
}

enum class CtorDtorKind { Neither, Ctor, Dtor };

inline CtorDtorKind classifyItaniumCtorDtor(const llvm::Function *function) {
  if (!function)
    return CtorDtorKind::Neither;
  const llvm::StringRef name = function->getName();
  if (!hasItaniumManglePrefix(name))
    return CtorDtorKind::Neither;

  struct CtorDtorScratch {
    llvm::ItaniumPartialDemangler demangler;
    llvm::StringMap<CtorDtorKind> cache;
    char *buf = nullptr;
    size_t bufCap = 0;
    ~CtorDtorScratch() { std::free(buf); }
  };
  static constexpr size_t kMaxCacheEntries = 4096;
  thread_local CtorDtorScratch scratch;

  auto it = scratch.cache.find(name);
  if (it != scratch.cache.end())
    return it->second;

  llvm::SmallString<128> nullTerminated(name);
  CtorDtorKind kind = CtorDtorKind::Neither;
  if (!scratch.demangler.partialDemangle(nullTerminated.c_str()) &&
      scratch.demangler.isCtorOrDtor()) {
    size_t sz = scratch.bufCap;
    char *base = scratch.demangler.getFunctionBaseName(scratch.buf, &sz);
    if (base) {
      scratch.buf = base;
      if (sz > scratch.bufCap)
        scratch.bufCap = sz;
      kind = (base[0] == '~') ? CtorDtorKind::Dtor : CtorDtorKind::Ctor;
    } else {
      kind = CtorDtorKind::Ctor;
    }
  }

  if (scratch.cache.size() >= kMaxCacheEntries)
    scratch.cache.clear();
  scratch.cache.try_emplace(name, kind);
  return kind;
}
} // namespace detail

inline bool isDestructor(const llvm::Function *function) {
  return detail::classifyItaniumCtorDtor(function) ==
         detail::CtorDtorKind::Dtor;
}
inline bool isConstructor(const llvm::Function *function) {
  return detail::classifyItaniumCtorDtor(function) ==
         detail::CtorDtorKind::Ctor;
}

/// Resolve a syntactically direct call target.
///
/// This follows pointer casts and global aliases, but does not perform
/// call-graph construction or indirect-call resolution.
inline const llvm::Function *getDirectCallee(const llvm::CallBase *Call) {
  if (Call == nullptr) {
    return nullptr;
  }

  if (const auto *Statepoint = llvm::dyn_cast<llvm::GCStatepointInst>(Call)) {
    return Statepoint->getActualCalledFunction();
  }

  const llvm::Value *CalledOperand = Call->getCalledOperand();
  if (CalledOperand == nullptr) {
    return nullptr;
  }

  CalledOperand = CalledOperand->stripPointerCastsAndAliases();
  return llvm::dyn_cast<llvm::Function>(CalledOperand);
}

inline llvm::Function *getDirectCallee(llvm::CallBase *Call) {
  return const_cast<llvm::Function *>(
      getDirectCallee(static_cast<const llvm::CallBase *>(Call)));
}

namespace detail {
template <typename InstT, typename CallT>
inline std::vector<InstT *> getNormalCallContinuationsImpl(CallT *Call) {
  std::vector<InstT *> Continuations;
  if (Call == nullptr) {
    return Continuations;
  }

  if (auto *Invoke = llvm::dyn_cast<llvm::InvokeInst>(Call)) {
    auto *Dest = Invoke->getNormalDest();
    if (!Dest->empty()) {
      Continuations.reserve(1);
      Continuations.push_back(&Dest->front());
    }
    return Continuations;
  }

  if (auto *CallBr = llvm::dyn_cast<llvm::CallBrInst>(Call)) {
    const unsigned NumSuccs = CallBr->getNumSuccessors();
    Continuations.reserve(NumSuccs);
    for (unsigned I = 0; I < NumSuccs; ++I) {
      auto *Successor = CallBr->getSuccessor(I);
      if (!Successor->empty()) {
        Continuations.push_back(&Successor->front());
      }
    }
    return Continuations;
  }

  if (auto *Next = Call->getNextNode()) {
    Continuations.reserve(1);
    Continuations.push_back(Next);
  }
  return Continuations;
}
} // namespace detail

/// Return the normal continuation instructions of a call-like instruction.
///
/// For invoke, this deliberately excludes the unwind destination. For callbr,
/// every successor is a normal continuation.
inline std::vector<const llvm::Instruction *>
getNormalCallContinuations(const llvm::CallBase *Call) {
  return detail::getNormalCallContinuationsImpl<const llvm::Instruction>(Call);
}

inline std::vector<llvm::Instruction *>
getNormalCallContinuations(llvm::CallBase *Call) {
  return detail::getNormalCallContinuationsImpl<llvm::Instruction>(Call);
}

} // namespace llvm_utils
} // namespace lotus
