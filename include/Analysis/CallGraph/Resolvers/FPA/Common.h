#pragma once

#include <bitset>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <list>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/ADT/Triple.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

namespace lotus {
namespace fpa {

struct FPAConfig {
  bool debugMode = false;
  int maxTypeLayer = 10;
};

inline const std::string vtblLabelBeforeDemangle = "_ZTV";
inline const std::string znLabel = "_ZN";

std::string getInstructionText(llvm::Value *inst);
std::string getInstructionText(llvm::Type *type);
std::string getValueInfo(llvm::Value *value);
std::string getTypeInfo(llvm::Type *type);

class Helper {
public:
  static std::string getValueName(llvm::Value *v) {
    if (!v->hasName())
      return std::to_string(reinterpret_cast<uintptr_t>(v));
    return v->getName().str();
  }

  static std::string getValueType(llvm::Value *v) {
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(v))
      return std::string(inst->getOpcodeName());
    return std::string("value " + std::to_string(v->getValueID()));
  }

  static std::string getValueRepr(llvm::Value *v) {
    std::string str;
    llvm::raw_string_ostream stm(str);
    v->print(stm);
    stm.flush();
    return str;
  }
};

using ModuleList = std::vector<std::pair<llvm::Module *, llvm::StringRef>>;
using ModuleNameMap = std::unordered_map<llvm::Module *, llvm::StringRef>;
using FuncSet = llvm::SmallPtrSet<llvm::Function *, 8>;
using CallInstSet = llvm::SmallPtrSet<llvm::CallInst *, 8>;
using CallerMap = llvm::DenseMap<llvm::Function *, CallInstSet>;
using CalleeMap = llvm::DenseMap<llvm::CallInst *, FuncSet>;

class CommonUtil {
public:
  std::string getValidStructName(std::string structName);
  std::string getValidStructName(llvm::StructType *Ty);
  std::string getFileName(llvm::DILocation *Loc,
                          llvm::DISubprogram *SP = nullptr);
  llvm::StringRef getCalledFuncName(llvm::CallInst *CI);
  llvm::DILocation *getSourceLocation(llvm::Instruction *I);
  llvm::Argument *getParamByArgNo(llvm::Function *F, int8_t ArgNo);
  size_t funcHash(llvm::Function *F, bool withName = false);
  size_t callHash(llvm::CallInst *CI);
  size_t typeHash(llvm::Type *Ty);
  size_t typeIdxHash(llvm::Type *Ty, int Idx = -1);
  size_t hashIdxHash(size_t Hs, int Idx = -1);
  size_t strIntHash(std::string str, int i);
  std::string structTyStr(llvm::StructType *STy);
  bool trimPathSlash(std::string &path, int slash);
  int64_t getGEPOffset(const llvm::Value *V, const llvm::DataLayout *DL);
  void LoadElementsStructNameMap(
      std::vector<std::pair<llvm::Module *, llvm::StringRef>> &Modules);

private:
  llvm::StringMap<std::set<llvm::StringRef>> elementsStructNameMap;
  llvm::DenseMap<const llvm::Type *, size_t> typeHashCache;
  llvm::DenseMap<const llvm::FunctionType *, size_t> funcTypeHashCache;
  llvm::DenseMap<const llvm::Function *, size_t> funcHashNoNameCache;
};

struct GlobalContext {
  GlobalContext() = default;

  FPAConfig Config;

  // Statistics
  unsigned NumVirtualCall = 0;
  unsigned NumFunctions = 0;
  unsigned NumFirstLayerTypeCalls = 0;
  unsigned NumSecondLayerTypeCalls = 0;
  unsigned NumSecondLayerTargets = 0;
  unsigned NumValidIndirectCalls = 0;
  unsigned NumIndirectCallTargets = 0;
  unsigned NumFirstLayerTargets = 0;
  unsigned NumConfinedFuncs = 0;
  unsigned NumSimpleIndCalls = 0;

  llvm::DenseMap<size_t, llvm::GlobalVariable *> Globals;
  std::map<uint64_t, llvm::Function *> GlobalFuncMap;
  FuncSet AddressTakenFuncs;
  CalleeMap Callees;
  CallerMap Callers;
  llvm::DenseMap<size_t, FuncSet> sigFuncsMap;
  std::vector<llvm::CallInst *> IndirectCallInsts;
  ModuleList Modules;
  ModuleNameMap ModuleMaps;
  std::set<std::string> InvolvedModules;
  CommonUtil util;
};

} // namespace fpa
} // namespace lotus
