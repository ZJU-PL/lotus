#include "Utils/LLVM/InstructionUtils.h"

#include "Utils/LLVM/Demangle.h"

#include <algorithm>
#include <memory>
#include <set>
#include <unordered_set>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Analysis/CFG.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Statepoint.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Path.h>

using namespace llvm;

// Returns true if the instruction operates on pointers.
bool InstructionUtils::isPointerInstruction(Instruction *I) {
  return isa<LoadInst>(I) || isa<StoreInst>(I) || isa<VAArgInst>(I);
}

// Returns the line number of the instruction from debug info.
unsigned InstructionUtils::getLineNumber(Instruction &I) {
  const DebugLoc &DL = I.getDebugLoc();
  return DL ? DL.getLine() : -1;
}

// Returns the name of the instruction or "No Name" if unnamed.
std::string InstructionUtils::getInstructionName(Instruction *I) {
  return I->hasName() ? DemangleUtils::demangleWithCleanup(I->getName())
                      : "No Name";
}

// Returns the name of the value or "No Name" if unnamed.
std::string InstructionUtils::getValueName(Value *v) {
  return v->hasName() ? DemangleUtils::demangleWithCleanup(v->getName())
                      : "No Name";
}

static std::string escapeJsonStringRef(llvm::StringRef input) {
  std::string out;
  out.reserve(input.size() + 8);
  size_t last = 0;
  const size_t n = input.size();
  for (size_t i = 0; i < n; ++i) {
    const char *esc = nullptr;
    switch (input[i]) {
    case '\\':
      esc = "\\\\";
      break;
    case '"':
      esc = "\\\"";
      break;
    case '/':
      esc = "\\/";
      break;
    case '\b':
      esc = "\\b";
      break;
    case '\f':
      esc = "\\f";
      break;
    case '\n':
      esc = "\\n";
      break;
    case '\r':
      esc = "\\r";
      break;
    case '\t':
      esc = "\\t";
      break;
    default:
      break;
    }
    if (esc) {
      if (i > last)
        out.append(input.data() + last, i - last);
      out.append(esc, 2);
      last = i + 1;
    }
  }
  if (last < n)
    out.append(input.data() + last, n - last);
  return out;
}

// Escapes special characters in a string for JSON output.
std::string InstructionUtils::escapeJsonString(const std::string &input) {
  return escapeJsonStringRef(input);
}

// Escapes a Value as a string for JSON output.
std::string InstructionUtils::escapeValueString(Value *currInstr) {
  llvm::SmallString<256> buf;
  llvm::raw_svector_ostream rso(buf);
  currInstr->print(rso);
  return escapeJsonStringRef(buf);
}

// Iteratively searches for debug location in predecessor blocks.
static DILocation *findDILocInPredecessors(Instruction *StartInst,
                                           llvm::StringRef fileName) {
  if (fileName.empty())
    return StartInst->getDebugLoc().get();
  if (DILocation *DL = StartInst->getDebugLoc().get()) {
    if (DL->getFilename().equals(fileName))
      return DL;
  }

  SmallPtrSet<BasicBlock *, 16> visited;
  SmallVector<Instruction *, 16> worklist;
  worklist.push_back(StartInst);

  while (!worklist.empty()) {
    Instruction *I = worklist.pop_back_val();
    if (DILocation *DL = I->getDebugLoc().get()) {
      if (DL->getFilename().equals(fileName))
        return DL;
    }

    BasicBlock *BB = I->getParent();
    if (!visited.insert(BB).second)
      continue;

    for (auto &Inst : BB->getInstList()) {
      DILocation *InstDL = Inst.getDebugLoc();
      if (InstDL && InstDL->getFilename().equals(fileName))
        return InstDL;
      if (&Inst == I)
        break;
    }

    // Push predecessors in reverse so LIFO pop visits them in original order.
    SmallVector<BasicBlock *, 4> preds(pred_begin(BB), pred_end(BB));
    for (auto it = preds.rbegin(); it != preds.rend(); ++it) {
      if (!visited.count(*it))
        worklist.push_back((*it)->getTerminator());
    }
  }
  return nullptr;
}

// Returns the filename associated with the function from debug info.
static llvm::StringRef getFunctionFileName(const Function *F) {
  if (!F)
    return {};
  if (const DISubprogram *subProgram = F->getSubprogram())
    return subProgram->getFilename();
  return {};
}

// Returns the correct debug location for an instruction.
DILocation *InstructionUtils::getCorrectInstrLocation(Instruction *I) {
  DILocation *DL = I->getDebugLoc().get();
  if (DL && DL->getFilename().endswith(".c"))
    return DL;

  const llvm::StringRef funcFileName = getFunctionFileName(I->getFunction());
  if (DL && (funcFileName.empty() || DL->getFilename().equals(funcFileName)))
    return DL;

  // Instruction is from an inlined function
  if (DILocation *actualLoc = findDILocInPredecessors(I, funcFileName))
    return actualLoc;

  return DL;
}

// Returns the line number for an instruction using correct location.
int InstructionUtils::getInstrLineNumber(Instruction *I) {
  DILocation *DL = getCorrectInstrLocation(I);
  return DL ? DL->getLine() : -1;
}

// ============================================================================
// New utility functions integrated from external source
// ============================================================================

// Static constant for known memory functions
static const std::unordered_set<std::string> KnownMemFuncs = {
    "malloc",
    "calloc",
    "realloc",
    "reallocarray",
    "memalign",
    "aligned_alloc",
    "valloc",
    "pvalloc",
    "posix_memalign",
    "mmap",
    "mmap64",
    "free",
    "free_sized",
    "free_aligned_size",
    "munmap",
    "strdup",
    "strndup",
    "asprintf",
    "aswprintf",
    "vasprintf",
    "vaswprintf",
    "getline",
    "getwline",
    "getdelim",
    "getwdelim",
    "allocate_at_least",
    "construct_at",
    "destroy_at",
    "destroy",
    "destroy_n",
    "new",
    "new[]",
    "delete",
    "delete[]",
    "tempnam",
    "get_current_dir_name",
    "realpath",
    "longjmp",
    "siglongjmp",
    "wcsdup",
    "wcsndup",
    "mbsdup",
    "mbsndup"};

namespace {
/// Bounded raw_ostream that captures at most 128 characters while translating
/// '\n' to '\t', avoiding megabyte string allocations when printing large IR
/// objects solely for truncated display.
class BoundedTruncateOstream final : public llvm::raw_ostream {
  static constexpr std::size_t kMaxLen = 128;
  std::string &Out;
  std::size_t Pos = 0;

  void write_impl(const char *Ptr, size_t Size) override {
    Pos += Size;
    const std::size_t cur = Out.size();
    if (cur >= kMaxLen)
      return;
    const std::size_t toCopy = std::min(Size, kMaxLen - cur);
    Out.resize(cur + toCopy);
    char *dst = Out.data() + cur;
    for (std::size_t i = 0; i < toCopy; ++i) {
      dst[i] = (Ptr[i] == '\n') ? '\t' : Ptr[i];
    }
  }

  uint64_t current_pos() const override { return Pos; }

public:
  explicit BoundedTruncateOstream(std::string &S)
      : llvm::raw_ostream(/*unbuffered=*/true), Out(S) {
    Out.reserve(kMaxLen);
  }
};

const llvm::StringSet<> &getKnownMemFuncSet() {
  static const llvm::StringSet<> Set = [] {
    llvm::StringSet<> S;
    for (const auto &Name : KnownMemFuncs)
      S.insert(Name);
    return S;
  }();
  return Set;
}
} // namespace

// Convert LLVM Value to printable string
std::string InstructionUtils::valueToString(const Value *V) {
  std::string S;
  if (V) {
    BoundedTruncateOstream RSO(S);
    V->print(RSO, true);
  }
  return S;
}

// Convert LLVM Type to printable string
std::string InstructionUtils::typeToString(const Type *T) {
  std::string S;
  if (T) {
    BoundedTruncateOstream RSO(S);
    T->print(RSO, true);
  }
  return S;
}

// Check if instruction is system-defined (not user code)
bool InstructionUtils::isSystemDefined(const Instruction *I) {
  if (!I)
    return true;
  if (auto *Sub = I->getFunction()->getSubprogram())
    return !Sub->getDirectory().startswith_insensitive("/home");
  return true;
}

// Get fully inlined source location
DILocation *InstructionUtils::getFullyInlinedSrcLoc(const Instruction *I) {
  if (!I)
    return nullptr;
  auto *DILoc = I->getDebugLoc().get();
  while (DILoc && DILoc->getInlinedAt())
    DILoc = DILoc->getInlinedAt();
  return DILoc;
}

// Get source location as row and column
std::pair<int64_t, int64_t>
InstructionUtils::getSourceLocation(const Instruction *I) {
  if (!I)
    return {-7, -7};
  DiagnosticLocation Loc(I->getDebugLoc());
  if (!Loc.isValid())
    return {-8, -8};
  return {Loc.getLine() ? (int64_t)Loc.getLine() : -9,
          Loc.getColumn() ? (int64_t)Loc.getColumn() : -9};
}

// Get source location string for a function
std::string
InstructionUtils::getSourceLocationString(const Function *F,
                                          const std::string &ModID) {
  DiagnosticLocation Loc(F ? F->getSubprogram() : nullptr);
  std::string FuncName =
      F ? DemangleUtils::demangle(F->getName().str()) : "unknown_function";
  std::string FileName =
      Loc.isValid() ? llvm::sys::path::filename(Loc.getAbsolutePath()).str()
                    : "unknown_file";
  return FuncName + ";;" + FileName + ";;" + ModID;
}

// Check if instruction is lifetime.start
bool InstructionUtils::isLifetimeStart(const Instruction *I) {
  if (auto *II = dyn_cast_or_null<IntrinsicInst>(I))
    return II->getIntrinsicID() == Intrinsic::lifetime_start;
  return false;
}

// Check if instruction is lifetime.end
bool InstructionUtils::isLifetimeEnd(const Instruction *I) {
  if (auto *II = dyn_cast_or_null<IntrinsicInst>(I))
    return II->getIntrinsicID() == Intrinsic::lifetime_end;
  return false;
}

// Get all alloca instructions for a lifetime marker
std::set<AllocaInst *> InstructionUtils::getAllocas(const IntrinsicInst *II) {
  std::set<AllocaInst *> Allocas;
  if (!II || !II->isLifetimeStartOrEnd())
    return Allocas;

  SmallVector<Value *, 4> SrcObjs;
  getUnderlyingObjectsForCodeGen(II->getOperand(1), SrcObjs);
  for (auto *Obj : SrcObjs)
    if (auto *AI = dyn_cast<AllocaInst>(Obj))
      Allocas.insert(AI);
  return Allocas;
}

// Check if address stays dead after lifetime.end
bool InstructionUtils::staysDead(IntrinsicInst *II) {
  if (!II || !isLifetimeEnd(II))
    return false;

  SmallVector<Value *, 4> SrcObjs;
  getUnderlyingObjectsForCodeGen(II->getOperand(1), SrcObjs);

  SmallPtrSet<Value *, 8> Visited;
  SmallVector<Instruction *, 8> Worklist;

  auto AddWork = [&](Instruction *I) {
    if (I && I != II && Visited.insert(I).second)
      Worklist.push_back(I);
  };

  for (auto *Obj : SrcObjs)
    if (auto *AI = dyn_cast<AllocaInst>(Obj))
      AddWork(AI);

  // Lazily construct DominatorTree & LoopInfo only if a lifetime.start user
  // is actually reached.
  std::unique_ptr<DominatorTree> DTree;
  std::unique_ptr<LoopInfo> LInfo;

  while (!Worklist.empty()) {
    auto *I = Worklist.pop_back_val();
    if (!I || I == II)
      continue;
    if (isLifetimeStart(I)) {
      if (!DTree) {
        DTree = std::make_unique<DominatorTree>(*II->getFunction());
        LInfo = std::make_unique<LoopInfo>(*DTree);
      }
      if (isPotentiallyReachable(I, II, nullptr, DTree.get(), LInfo.get()))
        return false;
    }
    for (auto *U : I->users())
      if (auto *UI = dyn_cast<Instruction>(U))
        AddWork(UI);
  }
  return true;
}

// Check if call is possibly unsafe
bool InstructionUtils::isPossiblyUnsafe(const CallBase *CB) {
  return !CB || CB->hasRetAttr(Attribute::NoAlias) ||
         CB->hasFnAttr(Attribute::NoAlias) ||
         !CB->hasRetAttr(Attribute::NoFree) ||
         !CB->hasFnAttr(Attribute::NoFree) || !CB->doesNotAccessMemory() ||
         !CB->returnDoesNotAlias() || CB->mayReadOrWriteMemory() ||
         CB->mayHaveSideEffects() || CB->isIndirectCall() || CB->mayThrow();
}

// Check if function is possibly unsafe
bool InstructionUtils::isPossiblyUnsafe(Function *F,
                                        FunctionAnalysisManager *FAM) {
  if (!F || F->hasFnAttribute(Attribute::InaccessibleMemOnly) ||
      F->hasFnAttribute(Attribute::ReadNone) ||
      F->hasFnAttribute(Attribute::NoAlias) ||
      !F->hasFnAttribute(Attribute::NoFree) ||
      !F->callsFunctionThatReturnsTwice())
    return true;

  const auto &KnownSet = getKnownMemFuncSet();
  const llvm::StringRef RawName = F->getName();
  if (KnownSet.count(RawName) ||
      ((!RawName.empty() && (RawName[0] == '_' || RawName[0] == '?')) &&
       KnownSet.count(DemangleUtils::demangle(RawName))))
    return true;

  if (FAM) {
    auto &TLI = FAM->getResult<TargetLibraryAnalysis>(*F);
    LibFunc TLIF;
    if (isAllocationFn(F, &TLI) || (TLI.getLibFunc(*F, TLIF) && TLI.has(TLIF) &&
                                    isLibFreeFunction(F, TLIF)))
      return true;
  }
  return false;
}

// Check if memory access is fully safe
bool InstructionUtils::isFullySafeAccess(ObjectSizeOffsetVisitor &ObjSizeVis,
                                         Value *Addr, uint64_t TySize) {
  SizeOffsetType SizeOffset = ObjSizeVis.compute(Addr);
  if (!ObjSizeVis.bothKnown(SizeOffset))
    return false;
  uint64_t Size = SizeOffset.first.getZExtValue();
  int64_t Offset = SizeOffset.second.getSExtValue();
  return Offset >= 0 && Size >= uint64_t(Offset) &&
         Size - uint64_t(Offset) >= TySize / 8;
}

// Get known memory functions
const std::unordered_set<std::string> &
InstructionUtils::getKnownMemoryFunctions() {
  return KnownMemFuncs;
}
