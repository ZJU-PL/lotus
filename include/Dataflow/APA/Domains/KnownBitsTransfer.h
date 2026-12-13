#pragma once

#include "Dataflow/APA/Domains/KnownBitsDomain.h"
#include "Dataflow/APA/LLVM/AliasClobberCache.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/Optional.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Module.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace llvm {
class AAResults;
class BasicBlock;
class CallBase;
class Constant;
class DataLayout;
class ICmpInst;
class ReturnInst;
} // namespace llvm

namespace elimination {

/// Shared compiled transfer table and evaluation engine for both
/// intraprocedural and interprocedural KnownBits analyses.
class KnownBitsCompiledProgram final {
public:
  KnownBitsCompiledProgram() = default;

  void compileFunction(llvm::Function *F,
                       const KnownBitsDomain::universe_ptr &U,
                       llvm::AAResults *AA = nullptr);

  void compileFunction(llvm::Function *F,
                       const KnownBitsDomain::universe_ptr &U,
                       const AliasOracle &Alias);

  void compileModule(llvm::Module *M, const KnownBitsDomain::universe_ptr &U,
                     llvm::AAResults *AA = nullptr);

  void compileModule(llvm::Module *M, const KnownBitsDomain::universe_ptr &U,
                     const AliasOracle &Alias);

  KnownBitsState makeEntryState(llvm::Function *F) const;

  KnownBitsState applyEdge(const KnownBitsEdgeTransfer &Transfer,
                           const KnownBitsState &In,
                           bool InterproceduralCalls) const;

  KnownBitsState applyNormalInst(llvm::Instruction *Inst,
                                 const KnownBitsState &In,
                                 bool InterproceduralCalls) const;

  KnownBitsState applyCallFlow(llvm::Instruction *CallSite,
                               llvm::Function *Callee,
                               const KnownBitsState &In) const;

  KnownBitsState applyReturnFlow(llvm::Instruction *CallSite,
                                 llvm::Function *Callee,
                                 llvm::Instruction *ExitStmt,
                                 const KnownBitsState &In) const;

  KnownBitsState applyCallToRetFlow(llvm::Instruction *CallSite,
                                    const std::vector<llvm::Function *> &Callees,
                                    const KnownBitsState &In) const;

  KnownBitsValue resolveValue(const KnownBitsState &In,
                              const llvm::Value *V) const;

  static KnownBitsValue knownBitsOfConstant(const llvm::Constant *C,
                                            const llvm::DataLayout *DL = nullptr);

private:
  static constexpr std::size_t kInvalidIdx =
      (std::numeric_limits<std::size_t>::max)();

  enum class TransferKind : std::uint8_t {
    AllocaInt,
    Store,
    Load,
    BinaryOp,
    Cast,
    ICmp,
    Select,
    Phi,
    Freeze,
    Intrinsic,
    Call,
    Branch,
    Switch,
    UnknownInt,
  };

  struct OperandRef {
    KnownBitsValue StaticVal;
    bool IsStatic = false;
    std::size_t Idx = kInvalidIdx;
    const llvm::Value *Raw = nullptr;
  };

  struct CompiledTransfer {
    TransferKind Kind = TransferKind::UnknownInt;
    unsigned SubOpcode = 0;
    unsigned PredOrIntrinID = 0;
    unsigned DestWidth = 0;
    bool ExactScalarSlot = false;
    bool MayWriteMemory = false;
    bool IsMemIntrinsic = false;
    bool ReturnsInt = false;
    bool HasStaticConstant = false;
    KnownBitsValue StaticVal;
    std::size_t DefIdx = kInvalidIdx;
    std::size_t MemKeyIdx = kInvalidIdx;
    const llvm::Value *MemKeyRaw = nullptr;
    const llvm::BasicBlock *TrueBB = nullptr;
    const llvm::BasicBlock *FalseBB = nullptr;
    OperandRef Op0;
    OperandRef Op1;
    OperandRef Op2;
    llvm::SmallVector<OperandRef, 4> Ops;
  };

  struct DirectCallArg {
    OperandRef ActualOp;
    const llvm::Value *ActualMemKeyRaw = nullptr;
    std::size_t ActualMemKeyIdx = kInvalidIdx;
    const llvm::Argument *FormalRaw = nullptr;
    std::size_t FormalIdx = kInvalidIdx;
    unsigned FormalWidth = 0;
    bool FormalIsInt = false;
    bool FormalIsPtr = false;
    bool ActualIsExactScalarPtr = false;
  };

  struct DirectCallInfo {
    llvm::Function *Callee = nullptr;
    llvm::SmallVector<DirectCallArg, 4> Args;
  };

  KnownBitsDomain::universe_ptr U;
  const llvm::DataLayout *DL = nullptr;
  AliasOracle Alias;
  llvm::DenseMap<const llvm::Instruction *, CompiledTransfer> Transfers;
  llvm::DenseMap<const llvm::CallBase *, DirectCallInfo> DirectCalls;
  llvm::DenseMap<const llvm::CallBase *, std::size_t> CallSiteIndices;
  llvm::DenseMap<const llvm::ReturnInst *, OperandRef> ReturnInfos;
  llvm::DenseMap<const llvm::Function *,
                 llvm::SmallVector<std::pair<std::size_t, unsigned>, 4>>
      FunctionIntArgs;
  mutable std::vector<std::uint16_t> PointerMaskPages;
  mutable std::vector<std::uint16_t> GlobalMaskPages;
  mutable std::size_t SyncedUniverseCount = 0;
  mutable AliasClobberCache ClobberCache;

  void reset();
  void compileFunctionBody(llvm::Function &F, bool CollectInterMetadata);
  void syncUniverseMasks() const;
  KnownBitsState filterGlobals(const KnownBitsState &In) const;
  void clobberMemoryByCall(const llvm::CallBase *Call,
                           KnownBitsState &Out) const;

  KnownBitsValue resolveOp(const KnownBitsState &In, const OperandRef &Op,
                           bool SameUniverse) const;
  KnownBitsState withDef(const KnownBitsState &In, std::size_t KeyIdx,
                         const llvm::Value *KeyRaw, const KnownBitsValue &Val,
                         bool SameUniverse) const;

  bool refineValue(const KnownBitsState &Base,
                   llvm::Optional<KnownBitsState> &Mut, const llvm::Value *V,
                   const KnownBitsValue &Constraint, unsigned Depth,
                   bool SameUniverse) const;
  bool refineICmpConstraint(const KnownBitsState &Base,
                            llvm::Optional<KnownBitsState> &Mut,
                            llvm::ICmpInst *ICmp, bool AssumeTrue,
                            bool SameUniverse) const;
  bool refineCondition(const KnownBitsState &Base,
                       llvm::Optional<KnownBitsState> &Mut,
                       const llvm::Value *Cond, bool AssumeTrue,
                       bool SameUniverse, bool RecordCondValue = true) const;
};

} // namespace elimination
