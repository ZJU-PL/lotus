//
// Created by prophe cheng on 2024/1/3.
//

#include "Analysis/CallGraph/Resolvers/FPA/Common.h"


#include <algorithm>
#include <cctype>
#include <cstring>
#include <unistd.h>
#include <utility>

#include <llvm/ADT/Hashing.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Operator.h>
#define OP llvm::errs()

namespace lotus {
namespace fpa {
using namespace llvm;
using namespace std;

bool CommonUtil::trimPathSlash(string &path, int slash) {
  while (slash > 0) {
    path = path.substr(path.find('/') + 1);
    --slash;
  }

  return true;
}

string CommonUtil::getFileName(DILocation *Loc, DISubprogram *SP) {
  string FN;
  if (Loc)
    FN = Loc->getFilename().str();
  else if (SP)
    FN = SP->getFilename().str();
  else
    return "";

  int slashToTrim = 2;
  char *user = getlogin();
  if (strstr(user, "kjlu")) {
    slashToTrim = 0;
    trimPathSlash(FN, slashToTrim);
  } else {
    // OP << "== Warning: please specify the path of linux source.";
  }
  return FN;
}

// ToDo：考虑匿名结构体
string CommonUtil::getValidStructName(string structName) {
  // 查找最后一个点的位置
  size_t lastDotPos = structName.find_last_of('.');

  // 如果 structName 中包含 "anno"，直接返回 structName
  if (structName.find("anon") != std::string::npos)
    return structName;

  // 如果没有点，或者点后面不是数字，则直接返回原始字符串
  if (lastDotPos == std::string::npos || !isdigit(structName[lastDotPos + 1]))
    return structName;

  // 返回去除数字后缀的字符串
  return structName.substr(0, lastDotPos);
}

string CommonUtil::getValidStructName(StructType *STy) {
  string struct_name = STy->getName().str();
  string valid_struct_name = getValidStructName(struct_name);
  return valid_struct_name;
}

StringRef CommonUtil::getCalledFuncName(CallInst *CI) {
  Value *V;
  V = CI->getCalledOperand();
  assert(V);

  InlineAsm *IA = dyn_cast<InlineAsm>(V);
  if (IA)
    return StringRef(IA->getAsmString());

  User *UV = dyn_cast<User>(V);
  if (UV) {
    if (UV->getNumOperands() > 0) {
      Value *VUV = UV->getOperand(0);
      return VUV->getName();
    }
  }

  return V->getName();
}

// 获取指令I的源代码位置信息
DILocation *CommonUtil::getSourceLocation(Instruction *I) {
  if (!I)
    return NULL;

  MDNode *N = I->getMetadata("dbg");
  if (!N)
    return NULL;

  DILocation *Loc = dyn_cast<DILocation>(N);
  if (!Loc || Loc->getLine() < 1)
    return NULL;

  return Loc;
}

// 获取函数F的第ArgNo个参数对象
Argument *CommonUtil::getParamByArgNo(Function *F, int8_t ArgNo) {
  if (ArgNo < 0 || static_cast<size_t>(ArgNo) >= F->arg_size())
    return NULL;

  int8_t idx = 0;
  Function::arg_iterator ai = F->arg_begin();
  while (idx != ArgNo) {
    ++ai;
    ++idx;
  }
  return ai;
}

// 从所有模块加载结构体信息，初始化使用
void CommonUtil::LoadElementsStructNameMap(
    vector<pair<Module *, StringRef>> &Modules) {
  // 遍历所有的模块
  for (auto M : Modules) {
    // 遍历所有非匿名结构体
    for (auto *STy : M.first->getIdentifiedStructTypes()) {
      assert(STy->hasName());
      if (STy->isOpaque()) // 必须有定义，不能只是声明
        continue;

      string strSTy = structTyStr(STy); // 基于每个成员变量类型构建该类型的key
      elementsStructNameMap[strSTy].insert(STy->getName());
    }
  }
}

void cleanString(string &str) {
  // Remove leading C++ class pointer parameter "(%class.<ident>*,?" without
  // compiling a std::regex on every call.
  size_t pos = str.find("(%class.");
  if (pos != string::npos) {
    size_t i = pos + 8;
    const size_t n = str.size();
    size_t identStart = i;
    while (i < n && (std::isalnum(static_cast<unsigned char>(str[i])) ||
                     str[i] == '_')) {
      ++i;
    }
    if (i > identStart && i < n && str[i] == '*') {
      ++i;
      if (i < n && str[i] == ',') {
        ++i;
      }
      str.erase(pos + 1, i - (pos + 1));
    }
  }
  string::iterator end_pos = remove(str.begin(), str.end(), ' ');
  str.erase(end_pos, str.end());
}

// 计算函数F的hash值
size_t CommonUtil::funcHash(Function *F, bool withName) {
  if (!withName) {
    auto It = funcHashNoNameCache.find(F);
    if (It != funcHashNoNameCache.end())
      return It->second;
    FunctionType *FTy = F->getFunctionType();
    auto FTIt = funcTypeHashCache.find(FTy);
    if (FTIt != funcTypeHashCache.end()) {
      funcHashNoNameCache[F] = FTIt->second;
      return FTIt->second;
    }
    string sig;
    raw_string_ostream rso(sig);
    FTy->print(rso);
    rso.flush();
    cleanString(sig);
    size_t H = hash<string>{}(sig);
    funcTypeHashCache[FTy] = H;
    funcHashNoNameCache[F] = H;
    return H;
  }

  string sig;
  raw_string_ostream rso(sig);
  FunctionType *FTy = F->getFunctionType();
  FTy->print(rso);
  rso.flush();
  sig += F->getName();
  cleanString(sig);
  return hash<string>{}(sig);
}

// 获取callsite对应的signature
size_t CommonUtil::callHash(CallInst *CI) {
  FunctionType *FTy = CI->getFunctionType();
  auto It = funcTypeHashCache.find(FTy);
  if (It != funcTypeHashCache.end())
    return It->second;

  string sig;
  raw_string_ostream rso(sig);
  FTy->print(rso);
  rso.flush();
  cleanString(sig);
  size_t H = hash<string>{}(sig);
  funcTypeHashCache[FTy] = H;
  return H;
}

string CommonUtil::structTyStr(StructType *STy) {
  string ty_str;
  ty_str.reserve(STy->getNumElements() * 2);
  for (auto *Ty : STy->elements()) {
    ty_str += to_string(Ty->getTypeID());
  }
  return ty_str;
}

size_t CommonUtil::typeHash(Type *Ty) {
  auto CacheIt = typeHashCache.find(Ty);
  if (CacheIt != typeHashCache.end())
    return CacheIt->second;

  string ty_str;
  if (StructType *STy = dyn_cast<StructType>(Ty)) {
    if (STy->hasName()) {
      ty_str = getValidStructName(STy);
      ty_str += ",";
      ty_str += itostr(STy->getNumElements());
    } else {
      string sstr = structTyStr(STy);
      auto It = elementsStructNameMap.find(sstr);
      if (It != elementsStructNameMap.end() && !It->second.empty())
        ty_str = It->second.begin()->str();
    }
  } else {
    raw_string_ostream rso(ty_str);
    Ty->print(rso);
    rso.flush();
    string::iterator end_pos = remove(ty_str.begin(), ty_str.end(), ' ');
    ty_str.erase(end_pos, ty_str.end());
  }
  size_t H = hash<string>{}(ty_str);
  typeHashCache[Ty] = H;
  return H;
}

size_t CommonUtil::hashIdxHash(size_t Hs, int Idx) {
  return static_cast<size_t>(llvm::hash_combine(Hs, Idx));
}

size_t CommonUtil::typeIdxHash(Type *Ty, int Idx) {
  return hashIdxHash(typeHash(Ty), Idx);
}

size_t CommonUtil::strIntHash(string str, int i) {
  hash<string> str_hash;
  // FIXME: remove pos
  size_t pos = str.rfind("/");
  return str_hash(str.substr(0, pos) + to_string(i));
}

int64_t CommonUtil::getGEPOffset(const Value *V, const DataLayout *DL) {
  const GEPOperator *GEP = dyn_cast<GEPOperator>(V);

  int64_t offset = 0;
  const Value *baseValue = GEP->getPointerOperand()->stripPointerCasts();
  if (const ConstantExpr *cexp = dyn_cast<ConstantExpr>(baseValue))
    if (cexp->getOpcode() == Instruction::GetElementPtr) {
      // FIXME: this looks incorrect
      offset += getGEPOffset(cexp, DL);
    }
  Type *ptrTy = GEP->getSourceElementType();

  SmallVector<Value *, 4> indexOps(GEP->op_begin() + 1, GEP->op_end());
  // Make sure all indices are constants
  for (unsigned i = 0, e = indexOps.size(); i != e; ++i) {
    if (!isa<ConstantInt>(indexOps[i]))
      indexOps[i] = ConstantInt::get(Type::getInt32Ty(ptrTy->getContext()), 0);
  }

  // LLVM 14 compatible method to calculate offset
  APInt apOffset(DL->getPointerSizeInBits(), 0);
  if (GEP->accumulateConstantOffset(*DL, apOffset)) {
    offset += apOffset.getSExtValue();
  } else {
    // Manual calculation of offset as fallback
    Type *currentType = ptrTy;
    for (unsigned i = 0, e = indexOps.size(); i != e; ++i) {
      if (StructType *STy = dyn_cast<StructType>(currentType)) {
        if (ConstantInt *CI = dyn_cast<ConstantInt>(indexOps[i])) {
          unsigned fieldNo = CI->getZExtValue();
          offset += DL->getStructLayout(STy)->getElementOffset(fieldNo);
          currentType = STy->getTypeAtIndex(CI);
        }
      } else if (ArrayType *AT = dyn_cast<ArrayType>(currentType)) {
        currentType = AT->getElementType();
        if (ConstantInt *CI = dyn_cast<ConstantInt>(indexOps[i])) {
          int64_t arrayIdx = CI->getSExtValue();
          if (arrayIdx != 0) {
            offset +=
                arrayIdx * DL->getTypeAllocSize(currentType).getFixedValue();
          }
        }
      }
    }
  }

  return offset;
}

string getInstructionText(Value *inst) {
  if (Function *F = dyn_cast<Function>(inst))
    return F->getName().str();
  string instructionText;
  raw_string_ostream stream(instructionText);
  inst->print(stream);
  stream.flush();
  return instructionText;
}

string getInstructionText(Type *type) {
  string instructionText;
  raw_string_ostream stream(instructionText);
  type->print(stream);
  stream.flush();
  return instructionText;
}

string getValueInfo(Value *value) {
  string inst_name;
  raw_string_ostream rso(inst_name);
  value->print(rso);
  return rso.str();
}

string getTypeInfo(Type *type) {
  string inst_name;
  raw_string_ostream rso(inst_name);
  type->print(rso);
  return rso.str();
}
} // namespace fpa
} // namespace lotus
