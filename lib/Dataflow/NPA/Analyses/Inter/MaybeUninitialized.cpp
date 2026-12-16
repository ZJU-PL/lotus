/*
 *
 * Author: rainoftime
 */
#include "Dataflow/NPA/Analyses/Inter/MaybeUninitialized.h"

#include "Dataflow/NPA/LLVM/ForwardInterEngine.h"
#include "Dataflow/NPA/LLVM/IntraEngine.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>

namespace npa {

extern template struct NPASolver<TaintTransformer>;

namespace {

class UninitializedInfo {
public:
  explicit UninitializedInfo(llvm::Module &M) { buildUniverse(M); }

  unsigned getBitWidth() const { return nextBit == 0 ? 1 : nextBit; }

  unsigned getValueBit(const llvm::Value *V) const {
    if (!V || (!llvm::isa<llvm::Argument>(V) &&
               !llvm::isa<llvm::Instruction>(V)))
      return invalidBit();
    auto It = valueBits.find(V);
    if (It == valueBits.end())
      return invalidBit();
    return It->second;
  }

  unsigned getMemoryBit(const llvm::Value *V) const {
    const llvm::Value *Mem = normalizeMemory(V);
    auto It = memoryBits.find(Mem);
    if (It == memoryBits.end())
      return invalidBit();
    return It->second;
  }

  static unsigned invalidBit() { return static_cast<unsigned>(-1); }

private:
  unsigned nextBit = 0;
  std::unordered_map<const llvm::Value *, unsigned> valueBits;
  std::unordered_map<const llvm::Value *, unsigned> memoryBits;

  static const llvm::Value *normalizeMemory(const llvm::Value *V) {
    if (!V || !V->getType()->isPointerTy())
      return nullptr;
    return llvm::getUnderlyingObject(V->stripPointerCasts());
  }

  void addValueBit(const llvm::Value *V) {
    if (!V || valueBits.count(V))
      return;
    valueBits.emplace(V, nextBit++);
  }

  void addMemoryBit(const llvm::Value *V) {
    const llvm::Value *Mem = normalizeMemory(V);
    if (!Mem || memoryBits.count(Mem))
      return;
    memoryBits.emplace(Mem, nextBit++);
  }

  void buildUniverse(llvm::Module &M) {
    for (auto &F : M) {
      if (F.isDeclaration())
        continue;
      for (auto &Arg : F.args()) {
        addValueBit(&Arg);
        addMemoryBit(&Arg);
      }
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (!I.getType()->isVoidTy())
            addValueBit(&I);
          if (llvm::isa<llvm::AllocaInst>(&I))
            addMemoryBit(&I);
          if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I))
            addMemoryBit(Load->getPointerOperand());
          if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I))
            addMemoryBit(Store->getPointerOperand());
          if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            for (llvm::Use &Arg : Call->args())
              addMemoryBit(Arg.get());
          }
        }
      }
    }
  }
};

class MaybeUninitializedAnalysis {
public:
  using D = TaintTransformer;
  using FactType = D::fact_type;
  using Exp = Exp0<D>;
  using E = E0<D>;

  explicit MaybeUninitializedAnalysis(llvm::Module &M) : info(M) {}

  FactType getEntryValue() const { return {}; }

  E getTransfer(llvm::Instruction &I, E currentPath) {
    if (llvm::isa<llvm::CallBase>(&I))
      return currentPath;

    D::value_type transfer = D::one();
    bool updated = false;

    if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      unsigned valueBit = info.getValueBit(Alloca);
      if (valueBit != UninitializedInfo::invalidBit()) {
        assignZero(transfer, valueBit);
        updated = true;
      }
      unsigned memBit = info.getMemoryBit(Alloca);
      if (memBit != UninitializedInfo::invalidBit()) {
        assignGen(transfer, memBit);
        updated = true;
      }
    } else if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
      updated |= assignFromValue(transfer,
                                 info.getMemoryBit(Store->getPointerOperand()),
                                 Store->getValueOperand());
    } else if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      unsigned srcBit = info.getMemoryBit(Load->getPointerOperand());
      unsigned dstBit = info.getValueBit(Load);
      unsigned sources[1] = {srcBit};
      updated |= assignFromSources(
          transfer, dstBit,
          srcBit != UninitializedInfo::invalidBit()
              ? llvm::ArrayRef<unsigned>(sources, 1)
              : llvm::ArrayRef<unsigned>(),
          false);
    } else if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
      const llvm::Value *op0 = Cast->getOperand(0);
      updated |= assignFromOperands(transfer, info.getValueBit(Cast),
                                    llvm::ArrayRef<const llvm::Value *>(&op0, 1));
    } else if (auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      const llvm::Value *ptr = GEP->getPointerOperand();
      updated |= assignFromOperands(transfer, info.getValueBit(GEP),
                                    llvm::ArrayRef<const llvm::Value *>(&ptr, 1));
    } else if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
      const llvm::Value *ops[3] = {Select->getCondition(),
                                   Select->getTrueValue(),
                                   Select->getFalseValue()};
      updated |= assignFromOperands(transfer, info.getValueBit(Select), ops);
    } else if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
      llvm::SmallVector<const llvm::Value *, 4> incoming;
      incoming.reserve(Phi->getNumIncomingValues());
      for (unsigned i = 0; i < Phi->getNumIncomingValues(); ++i)
        incoming.push_back(Phi->getIncomingValue(i));
      updated |= assignFromOperands(transfer, info.getValueBit(Phi), incoming);
    } else if (auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
      const llvm::Value *ops[2] = {Cmp->getOperand(0), Cmp->getOperand(1)};
      updated |= assignFromOperands(transfer, info.getValueBit(Cmp), ops);
    } else if (auto *BinOp = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
      const llvm::Value *ops[2] = {BinOp->getOperand(0), BinOp->getOperand(1)};
      updated |= assignFromOperands(transfer, info.getValueBit(BinOp), ops);
    } else if (!I.getType()->isVoidTy()) {
      unsigned dstBit = info.getValueBit(&I);
      if (dstBit != UninitializedInfo::invalidBit()) {
        assignZero(transfer, dstBit);
        updated = true;
      }
    }

    if (!updated)
      return currentPath;
    if (currentPath) {
      if (currentPath->k == Exp::Term)
        return Exp::term(D::extend(transfer, currentPath->c));
      if (currentPath->k == Exp::Seq)
        return Exp::seq(D::extend(transfer, currentPath->c), currentPath->t);
    }
    return Exp::seq(transfer, std::move(currentPath));
  }

  D::value_type getCallEntryTransfer(const llvm::CallBase &Call,
                                     const llvm::Function &Callee) {
    D::value_type transfer = D::one();
    const size_t count = std::min<size_t>(
        Call.arg_size(), static_cast<size_t>(Callee.arg_size()));
    const auto *ParamIt = Callee.arg_begin();
    for (size_t i = 0; i < count; ++i, ++ParamIt) {
      assignFromValue(transfer, info.getValueBit(&*ParamIt),
                      Call.getArgOperand(i));
      assignPointerMemory(transfer, info.getMemoryBit(&*ParamIt),
                          Call.getArgOperand(i));
    }
    return transfer;
  }

  D::value_type getCallReturnTransfer(const llvm::CallBase &Call,
                                      const llvm::Function &Callee) {
    D::value_type transfer = D::one();

    if (!Call.getType()->isVoidTy()) {
      llvm::SmallVector<unsigned, 4> retBits;
      bool gen = false;
      for (const auto &BB : Callee) {
        if (const auto *Ret =
                llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator())) {
          const llvm::Value *RetVal = Ret->getReturnValue();
          if (llvm::isa<llvm::UndefValue>(RetVal))
            gen = true;
          unsigned bit = info.getValueBit(RetVal);
          if (bit != UninitializedInfo::invalidBit())
            retBits.push_back(bit);
        }
      }
      assignFromSources(transfer, info.getValueBit(&Call), retBits, gen);
    }

    const size_t count = std::min<size_t>(
        Call.arg_size(), static_cast<size_t>(Callee.arg_size()));
    const auto *ParamIt = Callee.arg_begin();
    for (size_t i = 0; i < count; ++i, ++ParamIt)
      assignPointerMemory(transfer, info.getMemoryBit(Call.getArgOperand(i)),
                          &*ParamIt);

    return transfer;
  }

  D::value_type getCallToReturnTransfer(const llvm::CallBase &Call) {
    D::value_type transfer = D::one();
    if (!Call.getType()->isVoidTy())
      assignZero(transfer, info.getValueBit(&Call));
    return transfer;
  }

  FactType applySummary(const D::value_type &summary, const FactType &fact) {
    return D::apply(summary, fact);
  }

  FactType joinFacts(const FactType &lhs, const FactType &rhs) {
    FactType result = lhs;
    result |= rhs;
    return result;
  }

  bool factsEqual(const FactType &lhs, const FactType &rhs) {
    return lhs == rhs;
  }

private:
  UninitializedInfo info;

  void clearDestination(D::value_type &transfer, unsigned destBit) const {
    if (destBit == UninitializedInfo::invalidBit())
      return;
    D::clearOutput(transfer, destBit);
  }

  void assignZero(D::value_type &transfer, unsigned destBit) const {
    if (destBit == UninitializedInfo::invalidBit())
      return;
    clearDestination(transfer, destBit);
  }

  void assignGen(D::value_type &transfer, unsigned destBit) const {
    if (destBit == UninitializedInfo::invalidBit())
      return;
    clearDestination(transfer, destBit);
    D::addGen(transfer, destBit);
  }

  bool assignFromSources(D::value_type &transfer, unsigned destBit,
                         llvm::ArrayRef<unsigned> sourceBits, bool gen) const {
    if (destBit == UninitializedInfo::invalidBit())
      return false;
    clearDestination(transfer, destBit);
    for (unsigned bit : sourceBits) {
      if (bit != UninitializedInfo::invalidBit())
        D::addEdge(transfer, bit, destBit);
    }
    if (gen)
      D::addGen(transfer, destBit);
    return true;
  }

  bool assignFromValue(D::value_type &transfer, unsigned destBit,
                       const llvm::Value *V) const {
    bool gen = llvm::isa<llvm::UndefValue>(V);
    unsigned bit = info.getValueBit(V);
    return assignFromSources(
        transfer, destBit,
        bit != UninitializedInfo::invalidBit() ? llvm::ArrayRef<unsigned>(&bit, 1)
                                             : llvm::ArrayRef<unsigned>(),
        gen);
  }

  bool assignPointerMemory(D::value_type &transfer, unsigned destBit,
                           const llvm::Value *PtrLike) const {
    unsigned bit = info.getMemoryBit(PtrLike);
    return assignFromSources(
        transfer, destBit,
        bit != UninitializedInfo::invalidBit() ? llvm::ArrayRef<unsigned>(&bit, 1)
                                             : llvm::ArrayRef<unsigned>(),
        false);
  }

  bool assignFromOperands(D::value_type &transfer, unsigned destBit,
                          llvm::ArrayRef<const llvm::Value *> ops) const {
    llvm::SmallVector<unsigned, 4> bits;
    bool gen = false;
    for (const llvm::Value *Op : ops) {
      if (llvm::isa<llvm::UndefValue>(Op))
        gen = true;
      unsigned bit = info.getValueBit(Op);
      if (bit != UninitializedInfo::invalidBit())
        bits.push_back(bit);
    }
    return assignFromSources(transfer, destBit, bits, gen);
  }
};

} // namespace

InterMaybeUninitialized::Result
InterMaybeUninitialized::run(llvm::Module &M, bool verbose,
                             LinearStrategy linearStrategy,
                             IndirectCallResolutionMode callResolutionMode,
                             NewtonRoundStrategy roundStrategy) {
  MaybeUninitializedAnalysis analysis(M);
  auto engineResult =
      InterEngine<TaintTransformer, MaybeUninitializedAnalysis>::run(
          M, analysis, verbose, linearStrategy, callResolutionMode,
          roundStrategy);

  InterMaybeUninitialized::Result result;
  result.status = engineResult.status;
  result.summaries.insert(engineResult.summaries.begin(),
                          engineResult.summaries.end());
  result.blockFacts.insert(engineResult.blockEntryFacts.begin(),
                           engineResult.blockEntryFacts.end());
  return result;
}

namespace detail {

InterMaybeUninitialized::Result
runIntraMaybeUninitialized(llvm::Function &F, bool verbose,
                           LinearStrategy linearStrategy,
                           NewtonRoundStrategy roundStrategy) {
  MaybeUninitializedAnalysis analysis(*F.getParent());
  auto engineResult =
      IntraEngine<TaintTransformer, MaybeUninitializedAnalysis>::run(
          F, analysis, verbose, linearStrategy, roundStrategy);
  InterMaybeUninitialized::Result result;
  result.status = engineResult.status;
  result.summaries[{&F}] = std::move(engineResult.summary);
  result.blockFacts = std::move(engineResult.blockEntryFacts);
  return result;
}

} // namespace detail

} // namespace npa
