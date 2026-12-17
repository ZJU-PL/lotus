#include "Verification/Plasma/Memory/SingletonScalars.h"

#include "Verification/Plasma/Memory/SeaDsaRegions.h"

#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"

namespace lotus::plasma {
namespace {

using namespace llvm;
using symabs_ai::RegionKey;

// Each eligible global is a separate scalar. A missing binding is an unknown
// value (still tracked by the domain's normal region memory).
using Names = DenseMap<uint32_t, const Value *>;
using BlockNames = DenseMap<const BasicBlock *, Names>;

const SeaDsaRegions::Field *
singleton(const SeaDsaRegions &regions, const Function &fn, const Value &ptr,
          const Type *ty, const symabs_ai::ResolvedAccess &access) {
  if (!access.canStrongUpdate() || !ty->isIntegerTy() ||
      ty->getIntegerBitWidth() > 64)
    return nullptr;
  const auto &key = access.targets.front();
  if (key.offset != 0)
    return nullptr;
  const auto *field = regions.field(fn, ptr);
  if (!field || !field->singleton)
    field = regions.field(key);
  if (!field || field->key != key || field->isHeap || field->isSequence ||
      (field->kind != SeaDsaRegions::Kind::Integer &&
       field->kind != SeaDsaRegions::Kind::Bool))
    return nullptr;
  const auto *gv = dyn_cast_or_null<GlobalVariable>(field->singleton);
  if (!gv || gv->getValueType() != ty || gv->isDeclaration() ||
      gv->isInterposable() || gv->isThreadLocal() || gv->hasExternalWeakLinkage())
    return nullptr;
  return field;
}

// An SSA name survives a merge only when it is the same along every incoming
// edge. If the scalar itself has an SSA PHI, use that name instead.
Names inputNames(const BasicBlock &bb, const BlockNames &outputs,
                 const Loop *loop) {
  SmallVector<const Names *, 4> predecessorsToMerge;
  for (const auto *pred : predecessors(&bb)) {
    if (loop && loop->contains(pred))
      continue;
    auto found = outputs.find(pred);
    // An unvisited non-backedge can occur for irreducible control flow.
    if (found == outputs.end())
      return Names();
    predecessorsToMerge.push_back(&found->second);
  }
  if (predecessorsToMerge.empty())
    return Names();
  Names result;
  for (const auto &binding : *predecessorsToMerge.front()) {
    uint32_t id = binding.first;
    const auto *name = binding.second;
    if (llvm::all_of(predecessorsToMerge, [&](const Names *names) {
          return names->lookup(id) == name;
        })) {
      result.try_emplace(id, name);
      continue;
    }
    if (loop)
      continue;
    for (const auto &phi : bb.phis()) {
      if (phi.getType() != name->getType())
        continue;
      bool match = true;
      for (unsigned i = 0; i < phi.getNumIncomingValues(); ++i) {
        const auto &incoming = outputs.find(phi.getIncomingBlock(i))->second;
        if (incoming.lookup(id) != phi.getIncomingValue(i)) {
          match = false;
          break;
        }
      }
      if (match) {
        result.try_emplace(id, &phi);
        break;
      }
    }
  }
  return result;
}

void kill(Names &names, const SeaDsaRegions &regions, const RegionKey &key) {
  if (!key.isValid()) {
    names.clear();
    return;
  }
  names.erase(key.regionId);
  for (uint32_t alias : regions.equivalentRegions(key.regionId))
    names.erase(alias);
}

void invalidate(Names &names, const HeapRegionOracle &oracle,
                const SeaDsaRegions &regions, const Instruction &inst) {
  if (names.empty() || !inst.mayWriteToMemory())
    return;
  if (const auto *store = dyn_cast<StoreInst>(&inst)) {
    Type *type = store->getValueOperand()->getType();
    const auto bytes = oracle.getDataLayout().getTypeStoreSize(type);
    if (!bytes.isScalable()) {
      auto access = oracle.resolveAccess(*inst.getFunction(), store,
                                         store->getPointerOperand(),
                                         bytes.getFixedSize(), type);
      if (access.kind == AccessResolutionKind::ExactTargets &&
          !access.targets.empty()) {
        for (const auto &key : access.targets)
          kill(names, regions, key);
        return;
      }
    }
    names.clear();
    return;
  }
  const auto *call = dyn_cast<CallBase>(&inst);
  if (!call) {
    names.clear();
    return;
  }
  const auto effect = oracle.resolveModRef(*call);
  if (effect.modifiesUnknownMemory || effect.modifiesEscapedOrGlobals) {
    names.clear();
    return;
  }
  if (effect.updatesOptind && effect.optindRegion)
    kill(names, regions, *effect.optindRegion);
  for (const auto &key : effect.modifiedRegions)
    kill(names, regions, key);
}

} // namespace

SingletonScalars::SingletonScalars(const HeapRegionOracle &oracle) {
  const auto *regions = oracle.seaDsaRegions();
  if (!regions)
    return;
  const auto &dl = oracle.getDataLayout();
  for (const Function &fn : oracle.getModule()) {
    if (fn.empty())
      continue;
    BlockNames outputs;
    std::unique_ptr<LoopInfo> loops;
    for (const BasicBlock *bb : ReversePostOrderTraversal<const Function *>(&fn)) {
      const Loop *loop = nullptr;
      if (llvm::any_of(predecessors(bb), [&](const BasicBlock *pred) {
            return !outputs.count(pred);
          })) {
        if (!loops) {
          DominatorTree dom(const_cast<Function &>(fn));
          loops = std::make_unique<LoopInfo>(dom);
        }
        if (const auto *l = loops->getLoopFor(bb))
          if (l->getHeader() == bb)
            loop = l;
      }
      Names names = inputNames(*bb, outputs, loop);
      // A name from outside the loop dominates every iteration precisely
      // when no path around the loop can write its cell. Include nested
      // loops and every latch. Other cells use the normal domain widening.
      if (loop && !names.empty()) {
        for (const auto *block : loop->blocks()) {
          for (const auto &inst : *block) {
            invalidate(names, oracle, *regions, inst);
            if (names.empty())
              break;
          }
          if (names.empty())
            break;
        }
      }
      for (const auto &inst : *bb) {
        invalidate(names, oracle, *regions, inst);
        if (const auto *load = dyn_cast<LoadInst>(&inst)) {
          if (!load->isSimple() || !load->getType()->isIntegerTy() ||
              load->getType()->getIntegerBitWidth() > 64)
            continue;
          const auto *ptr = load->getPointerOperand();
          Type *type = load->getType();
          auto access = oracle.resolveAccess(
              fn, load, ptr, dl.getTypeStoreSize(type).getFixedSize(), type);
          if (const auto *field = singleton(*regions, fn, *ptr, type, access)) {
            const auto id = field->key.regionId;
            if (const auto *src = names.lookup(id))
              sources_.try_emplace(load, src);
            // Subsequent guards can narrow this load even when its stored
            // value was initially unknown.
            names[id] = load;
          }
        } else if (const auto *store = dyn_cast<StoreInst>(&inst)) {
          const Value *src = store->getValueOperand();
          Type *type = src->getType();
          if (!store->isSimple() || isa<UndefValue>(src) ||
              !type->isIntegerTy() || type->getIntegerBitWidth() > 64)
            continue;
          const auto *ptr = store->getPointerOperand();
          auto access = oracle.resolveAccess(
              fn, store, ptr, dl.getTypeStoreSize(type).getFixedSize(), type);
          if (const auto *field = singleton(*regions, fn, *ptr, type, access))
            names[field->key.regionId] = src;
        }
      }
      outputs.try_emplace(bb, std::move(names));
    }
  }
}

} // namespace lotus::plasma
