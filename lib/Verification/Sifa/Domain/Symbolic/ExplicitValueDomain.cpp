//===-- Verification/Sifa/Domain/Symbolic/ExplicitValueDomain.cpp ---------------===//
//
// Out-of-line implementations for ExplicitValueDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/Symbolic/ExplicitValueDomain.h"

#include "Verification/Sifa/Domain/Primitives/MachineInteger.h"

namespace lotus {
namespace sifa {

namespace {

bool mapsEqualIgnoringTop(
    const std::unordered_map<const llvm::Value *, ExplicitValue> &a,
    const std::unordered_map<const llvm::Value *, ExplicitValue> &b) {
  for (const auto &kv : a) {
    if (kv.second.isTop())
      continue;
    auto it = b.find(kv.first);
    if (it == b.end() || it->second != kv.second)
      return false;
  }
  for (const auto &kv : b) {
    if (kv.second.isTop())
      continue;
    auto it = a.find(kv.first);
    if (it == a.end() || it->second != kv.second)
      return false;
  }
  return true;
}

unsigned pointerBitWidth(const llvm::Type *ptrTy, const llvm::Module *M) {
  if (ptrTy && ptrTy->isPointerTy() && M)
    return M->getDataLayout().getPointerTypeSizeInBits(
        const_cast<llvm::Type *>(ptrTy));
  return 64;
}

const llvm::Module *moduleForInstruction(const llvm::Instruction &I) {
  if (const auto *BB = I.getParent())
    if (const auto *F = BB->getParent())
      return F->getParent();
  return nullptr;
}

bool isUndefOrPoison(const llvm::Value *v) {
  return !v || llvm::isa<llvm::UndefValue>(v) ||
         llvm::isa<llvm::PoisonValue>(v);
}

ExplicitValue ubOrTop(bool pruneOnUB) {
  return pruneOnUB ? ExplicitValue::bottom() : ExplicitValue::top();
}

} // namespace

void ExplicitValueState::setBottom(bool b) {
  isBottom_ = b;
  if (b) {
    map_.clear();
    memory_.clear();
    regionMemory_.clear();
    zeroInitRegions_.clear();
  }
}

ExplicitValue ExplicitValueState::literalValue(const llvm::Value *v) {
  if (const auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(v))
    return ExplicitValue::constant(constant->getValue());
  if (const auto *null = llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(v))
    if (null->getType()->getPointerAddressSpace() == 0)
      return ExplicitValue::constant(0);
  return ExplicitValue::top();
}

std::optional<ExplicitValue> ExplicitValueState::get(const llvm::Value *v) const {
  if (isBottom_)
    return ExplicitValue::top();
  auto it = map_.find(v);
  if (it == map_.end())
    return ExplicitValue::top();
  return it->second;
}

void ExplicitValueState::set(const llvm::Value *v, ExplicitValue val) {
  if (!v || isBottom_)
    return;
  if (val.isBottom()) {
    setBottom(true);
    return;
  }
  if (val.isTop())
    map_.erase(v);
  else
    map_[v] = std::move(val);
}

std::optional<ExplicitValue> ExplicitValueState::getMemory(const llvm::Value *region) const {
  if (isBottom_)
    return ExplicitValue::top();
  auto it = memory_.find(region);
  if (it == memory_.end())
    return ExplicitValue::top();
  return it->second;
}

void ExplicitValueState::setMemory(const llvm::Value *region, ExplicitValue val) {
  if (isBottom_)
    return;
  if (val.isBottom()) {
    setBottom(true);
    return;
  }
  if (val.isTop())
    memory_.erase(region);
  else
    memory_[region] = std::move(val);
}

bool ExplicitValueState::operator==(const ExplicitValueState &rhs) const {
  if (isBottom_ || rhs.isBottom_)
    return isBottom_ == rhs.isBottom_;
  return mapsEqualIgnoringTop(map_, rhs.map_) &&
         mapsEqualIgnoringTop(memory_, rhs.memory_) &&
         regionMemory_ == rhs.regionMemory_ &&
         zeroInitRegions_ == rhs.zeroInitRegions_;
}

ExplicitValueState ExplicitValueState::meet(const ExplicitValueState &other) const {
  if (isBottom_ || other.isBottom_)
    return ExplicitValueState(true);
  bool conflict = false;
  auto intersect = [&](const ExplicitValue &a, const ExplicitValue &b) {
    ExplicitValue m = a.meet(b);
    if (m.isBottom()) {
      conflict = true;
      return ExplicitValue::top();
    }
    return m;
  };
  ExplicitValueState out;
  for (const auto *state : {this, &other}) {
    for (const auto &entry : state->map_) {
      out.set(entry.first, intersect(*out.get(entry.first), entry.second));
      if (out.isBottom_ || conflict)
        return ExplicitValueState(true);
    }
    for (const auto &entry : state->memory_)
      out.setMemory(entry.first,
                    intersect(*out.getMemory(entry.first), entry.second));
    out.zeroInitRegions_.insert(state->zeroInitRegions_.begin(),
                                state->zeroInitRegions_.end());
  }
  out.regionMemory_ = regionMemory_;
  out.regionMemory_.meetWithFn(other.regionMemory_, intersect);
  // A zero-initialized object is a constraint on every access width, even
  // when its zero fact is not materialized as a smashed-memory entry.
  for (const auto &entry : out.regionMemory_.entries())
    if (out.zeroInitRegions_.count(entry.first.regionId))
      intersect(entry.second, ExplicitValue::constant(0));
  for (const auto &entry : out.regionMemory_.smashedEntries())
    if (out.zeroInitRegions_.count(entry.first))
      intersect(entry.second.val, ExplicitValue::constant(0));
  return conflict ? ExplicitValueState(true) : out;
}

void ExplicitValueState::project(const std::set<const llvm::Value *> &keep) {
  for (auto it = map_.begin(); it != map_.end();)
    if (!llvm::isa<llvm::Constant>(it->first) && !keep.count(it->first))
      it = map_.erase(it);
    else
      ++it;
}

void ExplicitValueState::rename(const std::map<const llvm::Value *, const llvm::Value *> &names) {
  std::set<const llvm::Value *> targets;
  for (const auto &entry : names) {
    requireVariable(entry.first);
    requireVariable(entry.second);
    if (entry.first->getType() != entry.second->getType() ||
        !targets.insert(entry.second).second)
      throw std::invalid_argument(
          "Explicit-value renaming must be injective and preserve types");
  }
  if (isBottom_)
    return;
  const auto before = map_;
  for (const auto &entry : names) {
    map_.erase(entry.first);
    map_.erase(entry.second);
  }
  for (const auto &entry : names) {
    const auto value = before.find(entry.first);
    set(entry.second,
        value == before.end() ? ExplicitValue::top() : value->second);
  }
}

void ExplicitValueState::assignCopy(const llvm::Value *destination, const llvm::Value *source) {
  requireVariable(destination);
  if (!source || destination->getType() != source->getType())
    throw std::invalid_argument("Explicit-value copy must preserve types");
  if (!isBottom_) {
    // LLVM definitions/attributes do not constrain mutable abstract names.
    // Literal constants are immutable and can be interpreted directly.
    if (llvm::isa<llvm::UndefValue>(source) ||
        llvm::isa<llvm::PoisonValue>(source)) {
      set(destination, ExplicitValue::top());
      return;
    }
    const bool literal = llvm::isa<llvm::ConstantInt>(source) ||
                         llvm::isa<llvm::ConstantPointerNull>(source);
    const auto value = literal ? literalValue(source) : *get(source);
    set(destination, value);
  }
}

bool ExplicitValueDomain::leq(const State &a, const State &b) const {
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  for (const auto &kv : b.map_) {
    if (!ExplicitRegionOps::leq(*a.get(kv.first), kv.second))
      return false;
  }
  for (const auto &kv : b.memory_) {
    if (!ExplicitRegionOps::leq(*a.getMemory(kv.first), kv.second))
      return false;
  }
  if (!a.regionMemory().leq(b.regionMemory()))
    return false;
  for (uint32_t z : b.zeroInitRegions()) {
    if (a.zeroInitRegions().count(z) == 0)
      return false;
  }
  return true;
}

ExplicitValueDomain::State ExplicitValueDomain::join(const State &a, const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State r;
  for (const auto &kv : a.map_) {
    auto ob = b.get(kv.first);
    if (ob.has_value() && !ob->isTop() && *ob == kv.second)
      r.set(kv.first, kv.second);
  }
  for (const auto &kv : a.memory_) {
    auto ob = b.getMemory(kv.first);
    if (ob.has_value() && !ob->isTop() && *ob == kv.second)
      r.setMemory(kv.first, kv.second);
  }
  r.regionMemory() = a.regionMemory();
  r.regionMemory().joinWith(b.regionMemory());
  for (uint32_t z : a.zeroInitRegions()) {
    if (b.zeroInitRegions().count(z) != 0)
      r.zeroInitRegions().insert(z);
  }
  return r;
}

std::vector<const llvm::Value *> ExplicitValueDomain::trackedVariables(const State &s) {
  std::vector<const llvm::Value *> variables;
  for (const auto &entry : s.map_)
    if (!llvm::isa<llvm::Constant>(entry.first))
      variables.push_back(entry.first);
  return variables;
}

ExplicitValueDomain::State ExplicitValueDomain::rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  s.rename(names);
  return s;
}

ExplicitValueDomain::State ExplicitValueDomain::post(const Transition &t, const State &in) const {
  if (in.isBottom())
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;
  auto begin =
      t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (begin != t.source->end() && llvm::isa<llvm::PHINode>(*begin))
    ++begin;
  if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)) {
    State out = in;
    const llvm::Function &F = *t.source->getParent();
    const HeapRegionOracle *O = resolveOracle(F.getParent());
    const llvm::DataLayout &dl = F.getParent()->getDataLayout();
    auto havocNonConfined = [&]() {
      out.regionMemory().eraseIf([&](const RegionKey &k) {
        return !O->isStrictlyLocalTo(k.regionId, F);
      });
      for (auto zit = out.zeroInitRegions().begin();
           zit != out.zeroInitRegions().end();) {
        if (!O->isStrictlyLocalTo(*zit, F))
          zit = out.zeroInitRegions().erase(zit);
        else
          ++zit;
      }
    };
    for (auto it = begin; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (needsConservativeMemoryHavoc(I, O != nullptr)) {
        out.clearMemory();
        out.regionMemory().clear();
        out.zeroInitRegions().clear();
      }
      if (O) {
        if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
          const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
          if (ts.isScalable()) {
            havocNonConfined();
          } else {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, SI->getPointerOperand(), ts.getFixedSize(),
                SI->getValueOperand()->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets)
                out.zeroInitRegions().erase(rk.regionId);
              out.regionMemory().havocRegions(ra.targets);
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              havocNonConfined();
            }
          }
        } else if (llvm::isa<llvm::AllocaInst>(&I)) {
          ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            out.regionMemory().havocRegionId(ra.targets.front().regionId);
            out.zeroInitRegions().erase(ra.targets.front().regionId);
          }
        } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory) {
            havocNonConfined();
          } else if (!eff.modifiedRegions.empty()) {
            out.regionMemory().havocRegions(eff.modifiedRegions);
            for (const RegionKey &mk : eff.modifiedRegions)
              out.zeroInitRegions().erase(mk.regionId);
          }
        }
      }
      if (I.getType()->isVoidTy())
        continue;
      if (I.getType()->isIntegerTy() || I.getType()->isPointerTy())
        out.set(&I, ExplicitValue::top());
    }
    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }
  State out = in;
  const llvm::Function &F = *t.source->getParent();
  const HeapRegionOracle *O = resolveOracle(F.getParent());
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();
  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    ExplicitValue callRes = ExplicitValue::top();
    if (O) {
      const CallModRefEffect eff = O->resolveModRef(CB);
      if (eff.modifiesUnknownMemory) {
        out.regionMemory().eraseIf(
            [&](const RegionKey &k) { return !O->isStrictlyLocalTo(k.regionId, F); });
        for (auto zit = out.zeroInitRegions().begin();
             zit != out.zeroInitRegions().end();) {
          if (!O->isStrictlyLocalTo(*zit, F))
            zit = out.zeroInitRegions().erase(zit);
          else
            ++zit;
        }
      } else if (!eff.modifiedRegions.empty()) {
        out.regionMemory().havocRegions(eff.modifiedRegions);
        for (const RegionKey &mk : eff.modifiedRegions)
          out.zeroInitRegions().erase(mk.regionId);
      }
      if (eff.returnsZeroInitialized && CB.getType()->isPointerTy()) {
        ResolvedAccess ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && !ra.targets.front().isSummary)
          out.zeroInitRegions().insert(ra.targets.front().regionId);
      }
      if (CB.getType()->isIntegerTy() &&
          CB.getType()->getIntegerBitWidth() <= 64 && eff.returnIntMin &&
          eff.returnIntMax && *eff.returnIntMin == *eff.returnIntMax) {
        const unsigned bw = CB.getType()->getIntegerBitWidth();
        callRes = ExplicitValue::constant(
            llvm::APInt(bw, static_cast<uint64_t>(*eff.returnIntMin),
                        /*isSigned=*/true));
      }
    }
    if (CB.getType()->isIntegerTy() || CB.getType()->isPointerTy())
      out.set(&CB, callRes);
  };
  for (auto it = begin; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.clearMemory();
      out.regionMemory().clear();
      out.zeroInitRegions().clear();
    }
    if (I.getType()->isVoidTy()) {
      if (O && llvm::isa<llvm::StoreInst>(&I)) {
        auto *SI = llvm::cast<llvm::StoreInst>(&I);
        const llvm::Value *ptr = SI->getPointerOperand();
        llvm::Type *valTy = SI->getValueOperand()->getType();
        const auto ts = dl.getTypeStoreSize(valTy);
        if (!ts.isScalable()) {
          ExplicitValue val = SI->isVolatile()
                                  ? ExplicitValue::top()
                                  : getConst(out, SI->getValueOperand());
          ResolvedAccess ra =
              O->resolveAccess(F, &I, ptr, ts.getFixedSize(), valTy);
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            for (const RegionKey &rk : ra.targets)
              out.zeroInitRegions().erase(rk.regionId);
            out.regionMemory().store(ra.targets, val);
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            out.regionMemory().eraseIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
            for (auto zit = out.zeroInitRegions().begin();
                 zit != out.zeroInitRegions().end();) {
              if (!O->isStrictlyLocalTo(*zit, F))
                zit = out.zeroInitRegions().erase(zit);
              else
                ++zit;
            }
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        bool isAssume = false;
        const llvm::Value *calleeOp =
            CB->getCalledOperand()
                ? CB->getCalledOperand()->stripPointerCasts()
                : nullptr;
        if (const auto *callee =
                llvm::dyn_cast_or_null<llvm::Function>(calleeOp)) {
          llvm::StringRef cname = callee->getName();
          if ((cname == "llvm.assume" || cname == "__VERIFIER_assume" ||
               cname == "__CPROVER_assume") &&
              CB->arg_size() >= 1) {
            isAssume = true;
            out = refineForCondition(std::move(out), CB->getArgOperand(0),
                                     true);
            if (out.isBottom())
              return out;
          }
        }
        if (!isAssume)
          applyCallEffect(*CB);
      }
      continue;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      applyCallEffect(*CB);
      continue;
    }
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      ExplicitValue res;
      if (O && llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          out.regionMemory().havocRegionId(ra.targets.front().regionId);
          out.zeroInitRegions().erase(ra.targets.front().regionId);
        }
        res = ExplicitValue::top();
      } else if (O && llvm::isa<llvm::LoadInst>(&I)) {
        const auto *LI = llvm::cast<llvm::LoadInst>(&I);
        const auto ts = dl.getTypeStoreSize(LI->getType());
        res = ExplicitValue::top();
        if (!LI->isVolatile() && !ts.isScalable()) {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, LI->getPointerOperand(), ts.getFixedSize(),
              LI->getType());
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            bool hasFirst = false;
            for (const RegionKey &k : ra.targets) {
              if (!k.isValid()) {
                res = ExplicitValue::top();
                break;
              }
              ExplicitValue v = out.regionMemory().lookup(k);
              if (v.isTop() && k.offset >= 0 && k.size > 0) {
                if (out.zeroInitRegions().count(k.regionId) != 0) {
                  v = ExplicitValue::constant(0);
                } else if (auto init = O->lookupGlobalInitForRegion(
                               k, /*atProgramEntry=*/false, LI->getType())) {
                  if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                    v = ExplicitValue::constant(0);
                  } else if (init->kind ==
                             ConstantScalarInit::Kind::Integer) {
                    v = ExplicitValue::constant(init->intVal);
                  }
                }
              }
              res = hasFirst ? res.join(v) : v;
              hasFirst = true;
              if (res.isTop())
                break;
            }
          }
        }
      } else if (O && llvm::isa<llvm::GetElementPtrInst>(&I)) {
        res = ExplicitValue::top();
      } else {
        res = transferInstruction(I, out, pruneOnUB_);
        if (res.isBottom())
          return bottom();
      }
      out.set(&I, res);
    }
  }
  out = refineForTakenEdge(t, std::move(out));
  return applyIncomingPhis(t, std::move(out));
}

ExplicitValueDomain::State ExplicitValueDomain::postCall(const Transition &t, const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Module *M =
      t.callee ? t.callee->getParent()
               : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  for (const auto &kv : callerState.map_) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.set(kv.first, kv.second);
  }
  for (const auto &kv : callerState.memory_)
    projected.setMemory(kv.first, kv.second);
  projected.regionMemory() = callerState.regionMemory();
  projected.zeroInitRegions() = callerState.zeroInitRegions();
  if (O) {
    projected.regionMemory().eraseIf([&](const RegionKey &k) {
      return (caller && O->isStrictlyLocalTo(k.regionId, *caller)) ||
             O->isLocalAllocaOf(k.regionId, *t.callee);
    });
    for (auto zit = projected.zeroInitRegions().begin();
         zit != projected.zeroInitRegions().end();) {
      if ((caller && O->isStrictlyLocalTo(*zit, *caller)) ||
          O->isLocalAllocaOf(*zit, *t.callee))
        zit = projected.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  }
  unsigned actualIndex = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIndex >= t.call->arg_size())
      break;
    projected.set(&formal,
                  getConst(callerState, t.call->getArgOperand(actualIndex)));
    ++actualIndex;
  }
  return projected;
}

ExplicitValueDomain::State ExplicitValueDomain::postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const HeapRegionOracle *O =
      callee ? resolveOracle(callee->getParent()) : oracle_;
  for (const auto &kv : calleeSummary.map_) {
    if (!isFunctionLocalValue(callee, kv.first))
      out.set(kv.first, kv.second);
  }
  out.memory_.clear();
  for (const auto &kv : calleeSummary.memory_) {
    if (!isFunctionLocalValue(callee, kv.first))
      out.setMemory(kv.first, kv.second);
  }
  out.regionMemory() = calleeSummary.regionMemory();
  out.zeroInitRegions() = calleeSummary.zeroInitRegions();
  if (O) {
    auto privateFrame = [&](uint32_t id) {
      return (callee && O->isLocalAllocaOf(id, *callee)) ||
             (caller && O->isStrictlyLocalTo(id, *caller));
    };
    out.regionMemory().eraseIf(
        [&](const RegionKey &k) { return privateFrame(k.regionId); });
    for (auto zit = out.zeroInitRegions().begin();
         zit != out.zeroInitRegions().end();) {
      if (privateFrame(*zit))
        zit = out.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  }
  if (O && caller) {
    std::set<uint32_t> privateRegions;
    for (const auto &kv : callerState.regionMemory().entries()) {
      if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
        privateRegions.insert(kv.first.regionId);
    }
    for (const auto &kv : callerState.regionMemory().smashedEntries())
      if (O->isStrictlyLocalTo(kv.first, *caller))
        privateRegions.insert(kv.first);
    for (uint32_t zid : callerState.zeroInitRegions()) {
      if (O->isStrictlyLocalTo(zid, *caller)) {
        privateRegions.insert(zid);
        out.zeroInitRegions().insert(zid);
      }
    }
    // Frame restoration copies constraints, including overlapping cells and
    // all access-width summaries; it does not perform memory writes.
    for (uint32_t region : privateRegions)
      out.regionMemory().copyRegionFrom(callerState.regionMemory(), region);
  }
  if (t.call && !t.call->getType()->isVoidTy())
    out.set(t.call, returnedValue(*callee, calleeSummary));
  return out;
}

std::optional<int64_t> ExplicitValueDomain::queryConstant(const State &state,
                                              const llvm::Value *v) {
  if (state.isBottom() || !v)
    return std::nullopt;
  const ExplicitValue ev = getConst(state, v);
  return ev.value;
}

std::optional<llvm::APInt>
ExplicitValueDomain::queryAPIntConstant(const State &state,
                                        const llvm::Value *v) {
  if (state.isBottom() || !v)
    return std::nullopt;
  const ExplicitValue ev = getConst(state, v);
  if (ev.isTop() || ev.isBottom())
    return std::nullopt;
  if (v->getType()->isIntegerTy())
    return ev.toAPInt(v->getType()->getIntegerBitWidth());
  return ev.apValue();
}

std::optional<uint64_t>
ExplicitValueDomain::queryUnsignedConstant(const State &state,
                                           const llvm::Value *v) {
  auto value = queryConstant(state, v);
  if (!value)
    return std::nullopt;
  if (!v || !v->getType()->isIntegerTy() ||
      v->getType()->getIntegerBitWidth() > 64)
    return static_cast<uint64_t>(*value);
  const unsigned width = v->getType()->getIntegerBitWidth();
  if (width == 64)
    return static_cast<uint64_t>(*value);
  return static_cast<uint64_t>(*value) & ((uint64_t{1} << width) - 1);
}

bool ExplicitValueDomain::isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V) {
  if (!F || !V)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
    return A->getParent() == F;
  return false;
}

const llvm::Value * ExplicitValueDomain::incomingValueForPredecessor(const llvm::PHINode &phi,
                              const llvm::BasicBlock *pred) {
  if (!pred)
    return nullptr;
  const int index =
      phi.getBasicBlockIndex(const_cast<llvm::BasicBlock *>(pred));
  if (index < 0)
    return nullptr;
  return phi.getIncomingValue(static_cast<unsigned>(index));
}

ExplicitValueDomain::State ExplicitValueDomain::applyIncomingPhis(const Transition &t, State out) {
  if (out.isBottom())
    return out;
  if (!t.source || !t.target || !t.landsAtBlockEntry())
    return out;
  std::vector<std::pair<const llvm::PHINode *, ExplicitValue>> updates;
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    updates.emplace_back(
        phi, getConst(out, incomingValueForPredecessor(*phi, t.source)));
  }
  for (const auto &u : updates)
    out.set(u.first, u.second);
  return out;
}

std::optional<int64_t> ExplicitValueDomain::constantIntValue(const llvm::ConstantInt *C) {
  if (!C || C->getBitWidth() > 64)
    return std::nullopt;
  if (C->getBitWidth() == 1)
    return C->isZero() ? int64_t{0} : int64_t{1};
  return C->getSExtValue();
}

int64_t ExplicitValueDomain::normalizeForBitWidth(int64_t val, unsigned bits) {
  if (bits == 0 || bits >= 64)
    return val;
  if (bits == 1)
    return static_cast<int64_t>(static_cast<uint64_t>(val) & uint64_t{1});
  uint64_t mask = (uint64_t{1} << bits) - 1;
  uint64_t u = static_cast<uint64_t>(val) & mask;
  if (u & (uint64_t{1} << (bits - 1)))
    u |= ~mask;
  return static_cast<int64_t>(u);
}

ExplicitValue ExplicitValueDomain::getConst(const State &s, const llvm::Value *V) {
  if (s.isBottom())
    return ExplicitValue::top();
  if (!V)
    return ExplicitValue::top();
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V))
    return ExplicitValue::constant(C->getValue());
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return ExplicitValue::constant(0);
    return ExplicitValue::top();
  }
  auto it = s.map_.find(V);
  if (it != s.map_.end() && !it->second.isTop())
    return it->second;
  return ExplicitValue::top();
}

bool ExplicitValueDomain::evaluatePredicate(llvm::CmpInst::Predicate predicate, int64_t lhs,
                                int64_t rhs) {
  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    return lhs == rhs;
  case llvm::CmpInst::ICMP_NE:
    return lhs != rhs;
  case llvm::CmpInst::ICMP_SLT:
    return lhs < rhs;
  case llvm::CmpInst::ICMP_SLE:
    return lhs <= rhs;
  case llvm::CmpInst::ICMP_SGT:
    return lhs > rhs;
  case llvm::CmpInst::ICMP_SGE:
    return lhs >= rhs;
  case llvm::CmpInst::ICMP_ULT:
    return static_cast<uint64_t>(lhs) < static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_ULE:
    return static_cast<uint64_t>(lhs) <= static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_UGT:
    return static_cast<uint64_t>(lhs) > static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_UGE:
    return static_cast<uint64_t>(lhs) >= static_cast<uint64_t>(rhs);
  default:
    return false;
  }
}

bool ExplicitValueDomain::evaluateAPIntPredicate(
    llvm::CmpInst::Predicate predicate, const llvm::APInt &lhs,
    const llvm::APInt &rhs) {
  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    return lhs.eq(rhs);
  case llvm::CmpInst::ICMP_NE:
    return lhs.ne(rhs);
  case llvm::CmpInst::ICMP_SLT:
    return lhs.slt(rhs);
  case llvm::CmpInst::ICMP_SLE:
    return lhs.sle(rhs);
  case llvm::CmpInst::ICMP_SGT:
    return lhs.sgt(rhs);
  case llvm::CmpInst::ICMP_SGE:
    return lhs.sge(rhs);
  case llvm::CmpInst::ICMP_ULT:
    return lhs.ult(rhs);
  case llvm::CmpInst::ICMP_ULE:
    return lhs.ule(rhs);
  case llvm::CmpInst::ICMP_UGT:
    return lhs.ugt(rhs);
  case llvm::CmpInst::ICMP_UGE:
    return lhs.uge(rhs);
  default:
    return false;
  }
}

ExplicitValueDomain::State ExplicitValueDomain::setValue(State out, const llvm::Value *value,
                        ExplicitValue explicitValue) {
  if (!value || llvm::isa<llvm::Constant>(value))
    return out;
  if (out.isBottom())
    return out;
  out.set(value, explicitValue);
  return out;
}

ExplicitValueDomain::State ExplicitValueDomain::refineLinearEquality(
    State out, const llvm::Value *expr, const llvm::APInt &targetVal) {
  if (out.isBottom() || !expr)
    return out;
  const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(expr);
  if (!bo || !bo->getType()->isIntegerTy() ||
      bo->getType()->getIntegerBitWidth() != targetVal.getBitWidth())
    return out;
  const unsigned w = targetVal.getBitWidth();
  const llvm::Value *op0 = bo->getOperand(0);
  const llvm::Value *op1 = bo->getOperand(1);
  const auto c0 = getConst(out, op0).toAPInt(w);
  const auto c1 = getConst(out, op1).toAPInt(w);
  auto assignOrCheck = [&](const llvm::Value *var, const llvm::APInt &val) -> State {
    const ExplicitValue inferred = ExplicitValue::constant(val);
    const ExplicitValue cur = getConst(out, var);
    if (!cur.isTop())
      return (cur == inferred) ? out : bottomState();
    return setValue(std::move(out), var, inferred);
  };
  switch (bo->getOpcode()) {
  case llvm::Instruction::Add:
    if (c1 && !c0)
      return assignOrCheck(op0, targetVal - *c1);
    if (c0 && !c1)
      return assignOrCheck(op1, targetVal - *c0);
    if (c0 && c1)
      return (*c0 + *c1).eq(targetVal) ? out : bottomState();
    break;
  case llvm::Instruction::Sub:
    if (c1 && !c0)
      return assignOrCheck(op0, targetVal + *c1);
    if (c0 && !c1)
      return assignOrCheck(op1, *c0 - targetVal);
    if (c0 && c1)
      return (*c0 - *c1).eq(targetVal) ? out : bottomState();
    break;
  case llvm::Instruction::Xor:
    if (c1 && !c0)
      return assignOrCheck(op0, targetVal ^ *c1);
    if (c0 && !c1)
      return assignOrCheck(op1, targetVal ^ *c0);
    if (c0 && c1)
      return (*c0 ^ *c1).eq(targetVal) ? out : bottomState();
    break;
  default:
    break;
  }
  return out;
}

ExplicitValueDomain::State ExplicitValueDomain::refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy) {
  llvm::CmpInst::Predicate predicate = cmp.getPredicate();
  if (!truthy)
    predicate = cmp.getInversePredicate();

  const llvm::Value *lhsValue = cmp.getOperand(0);
  const llvm::Value *rhsValue = cmp.getOperand(1);
  if (lhsValue == rhsValue && !isUndefOrPoison(lhsValue)) {
    switch (predicate) {
    case llvm::CmpInst::ICMP_EQ:
    case llvm::CmpInst::ICMP_SLE:
    case llvm::CmpInst::ICMP_SGE:
    case llvm::CmpInst::ICMP_ULE:
    case llvm::CmpInst::ICMP_UGE:
      return out;
    case llvm::CmpInst::ICMP_NE:
    case llvm::CmpInst::ICMP_SLT:
    case llvm::CmpInst::ICMP_SGT:
    case llvm::CmpInst::ICMP_ULT:
    case llvm::CmpInst::ICMP_UGT:
      return bottomState();
    default:
      break;
    }
  }

  const ExplicitValue lhs = getConst(out, lhsValue);
  const ExplicitValue rhs = getConst(out, rhsValue);
  if (!lhs.isTop() && !rhs.isTop()) {
    unsigned bw = 0;
    if (lhsValue->getType()->isIntegerTy())
      bw = lhsValue->getType()->getIntegerBitWidth();
    else if (lhsValue->getType()->isPointerTy())
      bw = pointerBitWidth(lhsValue->getType(), moduleForInstruction(cmp));
    if (bw > 0) {
      const auto la = lhs.toAPInt(bw);
      const auto ra = rhs.toAPInt(bw);
      if (la && ra)
        return evaluateAPIntPredicate(predicate, *la, *ra) ? out
                                                           : bottomState();
    }
  }

  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    if (!lhs.isTop()) {
      out = setValue(std::move(out), rhsValue, lhs);
      if (rhsValue->getType()->isIntegerTy()) {
        if (auto ap = lhs.toAPInt(rhsValue->getType()->getIntegerBitWidth()))
          out = refineLinearEquality(std::move(out), rhsValue, *ap);
      }
    } else if (!rhs.isTop()) {
      out = setValue(std::move(out), lhsValue, rhs);
      if (lhsValue->getType()->isIntegerTy()) {
        if (auto ap = rhs.toAPInt(lhsValue->getType()->getIntegerBitWidth()))
          out = refineLinearEquality(std::move(out), lhsValue, *ap);
      }
    }
    break;
  case llvm::CmpInst::ICMP_NE:
    if (!lhs.isTop() && !rhs.isTop() && lhs == rhs)
      return bottomState();
    break;
  case llvm::CmpInst::ICMP_ULE:
    if (lhsValue->getType()->isIntegerTy() && !rhs.isTop() && rhs.isZero()) {
      const unsigned bw = lhsValue->getType()->getIntegerBitWidth();
      const llvm::APInt zero(bw, 0);
      out = setValue(std::move(out), lhsValue, ExplicitValue::constant(zero));
      out = refineLinearEquality(std::move(out), lhsValue, zero);
    }
    break;
  case llvm::CmpInst::ICMP_UGE:
    if (rhsValue->getType()->isIntegerTy() && !lhs.isTop() && lhs.isZero()) {
      const unsigned bw = rhsValue->getType()->getIntegerBitWidth();
      const llvm::APInt zero(bw, 0);
      out = setValue(std::move(out), rhsValue, ExplicitValue::constant(zero));
      out = refineLinearEquality(std::move(out), rhsValue, zero);
    }
    break;
  case llvm::CmpInst::ICMP_ULT:
    if (lhsValue->getType()->isIntegerTy() && !rhs.isTop() && rhs.isZero())
      return bottomState();
    break;
  case llvm::CmpInst::ICMP_UGT:
    if (rhsValue->getType()->isIntegerTy() && !lhs.isTop() && lhs.isZero())
      return bottomState();
    break;
  default:
    break;
  }
  return out;
}

ExplicitValueDomain::State ExplicitValueDomain::refineForCondition(State out, const llvm::Value *condition,
                                  bool truthy, unsigned depth) {
  if (out.isBottom() || !condition)
    return out;
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
    return (!constant->isZero() == truthy) ? out : bottomState();
  }
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
    out = refineForPredicate(std::move(out), *cmp, truthy);
    if (out.isBottom())
      return out;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(condition)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      const llvm::Value *op0 = bo->getOperand(0);
      const llvm::Value *op1 = bo->getOperand(1);
      if (bo->getOpcode() == llvm::Instruction::And) {
        if (truthy) {
          out = refineForCondition(std::move(out), op0, true, depth + 1);
          out = refineForCondition(std::move(out), op1, true, depth + 1);
          if (out.isBottom())
            return out;
        } else {
          const ExplicitValue c0 = getConst(out, op0);
          const ExplicitValue c1 = getConst(out, op1);
          if (!c0.isTop() && !c0.isZero()) {
            out = refineForCondition(std::move(out), op1, false, depth + 1);
            if (out.isBottom())
              return out;
          } else if (!c1.isTop() && !c1.isZero()) {
            out = refineForCondition(std::move(out), op0, false, depth + 1);
            if (out.isBottom())
              return out;
          }
        }
      } else if (bo->getOpcode() == llvm::Instruction::Or) {
        if (!truthy) {
          out = refineForCondition(std::move(out), op0, false, depth + 1);
          out = refineForCondition(std::move(out), op1, false, depth + 1);
          if (out.isBottom())
            return out;
        } else {
          const ExplicitValue c0 = getConst(out, op0);
          const ExplicitValue c1 = getConst(out, op1);
          if (!c0.isTop() && c0.isZero()) {
            out = refineForCondition(std::move(out), op1, true, depth + 1);
            if (out.isBottom())
              return out;
          } else if (!c1.isTop() && c1.isZero()) {
            out = refineForCondition(std::move(out), op0, true, depth + 1);
            if (out.isBottom())
              return out;
          }
        }
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        const ExplicitValue c0 = getConst(out, op0);
        const ExplicitValue c1 = getConst(out, op1);
        if (!c0.isTop()) {
          out = refineForCondition(std::move(out), op1,
                                   !c0.isZero() ? !truthy : truthy, depth + 1);
          if (out.isBottom())
            return out;
        } else if (!c1.isTop()) {
          out = refineForCondition(std::move(out), op0,
                                   !c1.isZero() ? !truthy : truthy, depth + 1);
          if (out.isBottom())
            return out;
        }
      }
    }
  } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(condition)) {
    if (zext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      out = refineForCondition(std::move(out), zext->getOperand(0), truthy,
                               depth + 1);
      if (out.isBottom())
        return out;
      const unsigned dstBw = condition->getType()->getIntegerBitWidth();
      return setValue(std::move(out), condition,
                      ExplicitValue::constant(llvm::APInt(dstBw, truthy ? 1 : 0)));
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      out = refineForCondition(std::move(out), sext->getOperand(0), truthy,
                               depth + 1);
      if (out.isBottom())
        return out;
      const unsigned dstBw = condition->getType()->getIntegerBitWidth();
      return setValue(std::move(out), condition,
                      ExplicitValue::constant(truthy ? llvm::APInt::getAllOnes(dstBw)
                                                     : llvm::APInt(dstBw, 0)));
    }
  }

  const ExplicitValue current = getConst(out, condition);
  if (!current.isTop())
    return (!current.isZero() == truthy) ? out : bottomState();
  if (!truthy) {
    if (condition->getType()->isIntegerTy()) {
      return setValue(std::move(out), condition,
                      ExplicitValue::constant(llvm::APInt(
                          condition->getType()->getIntegerBitWidth(), 0)));
    }
    if (condition->getType()->isPointerTy() &&
        condition->getType()->getPointerAddressSpace() == 0) {
      return setValue(std::move(out), condition, ExplicitValue::constant(0));
    }
  } else if (condition->getType()->isIntegerTy(1)) {
    return setValue(std::move(out), condition,
                    ExplicitValue::constant(llvm::APInt(1, 1)));
  }
  return out;
}

ExplicitValueDomain::State ExplicitValueDomain::refineForSwitch(const Transition &t, State out,
                               const llvm::SwitchInst &switchInst) {
  const llvm::Value *cond = switchInst.getCondition();
  const ExplicitValue current = getConst(out, cond);
  const llvm::BasicBlock *target = t.target;
  if (!target || !cond->getType()->isIntegerTy())
    return out;
  const unsigned condBw = cond->getType()->getIntegerBitWidth();
  const auto curAP = current.toAPInt(condBw);

  if (switchInst.getDefaultDest() == target) {
    if (curAP) {
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        if (caseHandle.getCaseValue()->getValue().eq(*curAP))
          return bottomState();
      }
    }
    return out;
  }

  std::vector<llvm::APInt> matchedCases;
  for (const auto &caseHandle : switchInst.cases()) {
    if (caseHandle.getCaseSuccessor() != target)
      continue;
    matchedCases.push_back(caseHandle.getCaseValue()->getValue());
  }

  if (matchedCases.empty())
    return out;
  if (curAP) {
    bool found = false;
    for (const llvm::APInt &val : matchedCases) {
      if (val.eq(*curAP)) {
        found = true;
        break;
      }
    }
    return found ? out : bottomState();
  }
  if (matchedCases.size() == 1) {
    return setValue(std::move(out), cond,
                    ExplicitValue::constant(matchedCases.front()));
  }
  return out;
}

ExplicitValueDomain::State ExplicitValueDomain::refineForTakenEdge(const Transition &t, State out) {
  if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
      !t.landsAtBlockEntry())
    return out;
  const llvm::Instruction *terminator = t.source->getTerminator();
  if (const auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator)) {
    if (!branch->isConditional())
      return out;
    if (branch->getSuccessor(0) == branch->getSuccessor(1))
      return branch->getSuccessor(0) == t.target ? out : bottomState();
    if (branch->getSuccessor(0) == t.target)
      return refineForCondition(std::move(out), branch->getCondition(), true);
    if (branch->getSuccessor(1) == t.target)
      return refineForCondition(std::move(out), branch->getCondition(),
                                false);
    return bottomState();
  }
  if (const auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(terminator))
    return refineForSwitch(t, std::move(out), *switchInst);
  return out;
}

ExplicitValue ExplicitValueDomain::returnedValue(const llvm::Function &callee,
                                     const State &calleeSummary) {
  ExplicitValue result = ExplicitValue::top();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const ExplicitValue value =
        getConst(calleeSummary, ret->getReturnValue());
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : ExplicitValue::top();
}

ExplicitValue ExplicitValueDomain::transferInstruction(const llvm::Instruction &I,
                                           const State &state,
                                           bool pruneOnUB) {
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(&I))
    return ExplicitValue::constant(C->getValue());

  const bool isInt = I.getType()->isIntegerTy();
  const unsigned bw = isInt ? I.getType()->getIntegerBitWidth() : 0;
  if (isInt && bw == 0)
    return ExplicitValue::top();

  switch (I.getOpcode()) {
  case llvm::Instruction::Add: {
    if (!isInt)
      return ExplicitValue::top();
    const auto la = getConst(state, I.getOperand(0)).toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if (la && ra)
      return ExplicitValue::constant(*la + *ra);
    return ExplicitValue::top();
  }
  case llvm::Instruction::Sub: {
    if (!isInt)
      return ExplicitValue::top();
    if (I.getOperand(0) == I.getOperand(1) &&
        !isUndefOrPoison(I.getOperand(0)))
      return ExplicitValue::constant(llvm::APInt(bw, 0));
    const auto la = getConst(state, I.getOperand(0)).toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if (la && ra)
      return ExplicitValue::constant(*la - *ra);
    return ExplicitValue::top();
  }
  case llvm::Instruction::Mul: {
    if (!isInt)
      return ExplicitValue::top();
    const auto la = getConst(state, I.getOperand(0)).toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if ((la && la->isZero()) || (ra && ra->isZero()))
      return ExplicitValue::constant(llvm::APInt(bw, 0));
    if (la && ra)
      return ExplicitValue::constant(*la * *ra);
    return ExplicitValue::top();
  }
  case llvm::Instruction::SDiv: {
    if (!isInt)
      return ExplicitValue::top();
    const auto la = getConst(state, I.getOperand(0)).toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if (ra && ra->isZero())
      return ubOrTop(pruneOnUB);
    if (la && ra) {
      if (la->isMinSignedValue() && ra->isAllOnes())
        return ubOrTop(pruneOnUB);
      return ExplicitValue::constant(la->sdiv(*ra));
    }
    return ExplicitValue::top();
  }
  case llvm::Instruction::UDiv: {
    if (!isInt)
      return ExplicitValue::top();
    const auto la = getConst(state, I.getOperand(0)).toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if (ra && ra->isZero())
      return ubOrTop(pruneOnUB);
    if (la && ra)
      return ExplicitValue::constant(la->udiv(*ra));
    return ExplicitValue::top();
  }
  case llvm::Instruction::SRem: {
    if (!isInt)
      return ExplicitValue::top();
    const auto la = getConst(state, I.getOperand(0)).toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if (ra && ra->isZero())
      return ubOrTop(pruneOnUB);
    if (la && ra) {
      if (la->isMinSignedValue() && ra->isAllOnes())
        return ubOrTop(pruneOnUB);
      return ExplicitValue::constant(la->srem(*ra));
    }
    return ExplicitValue::top();
  }
  case llvm::Instruction::URem: {
    if (!isInt)
      return ExplicitValue::top();
    const auto la = getConst(state, I.getOperand(0)).toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if (ra && ra->isZero())
      return ubOrTop(pruneOnUB);
    if (la && ra)
      return ExplicitValue::constant(la->urem(*ra));
    return ExplicitValue::top();
  }
  case llvm::Instruction::Trunc: {
    const llvm::Value *op0 = I.getOperand(0);
    if (!isInt || !op0->getType()->isIntegerTy())
      return ExplicitValue::top();
    const unsigned srcBw = op0->getType()->getIntegerBitWidth();
    if (srcBw == 0 || bw >= srcBw)
      return ExplicitValue::top();
    if (const auto sa = getConst(state, op0).toAPInt(srcBw))
      return ExplicitValue::constant(sa->trunc(bw));
    return ExplicitValue::top();
  }
  case llvm::Instruction::ZExt: {
    const llvm::Value *op0 = I.getOperand(0);
    if (!isInt || !op0->getType()->isIntegerTy())
      return ExplicitValue::top();
    const unsigned srcBw = op0->getType()->getIntegerBitWidth();
    if (srcBw == 0 || bw <= srcBw)
      return ExplicitValue::top();
    if (const auto sa = getConst(state, op0).toAPInt(srcBw))
      return ExplicitValue::constant(sa->zext(bw));
    return ExplicitValue::top();
  }
  case llvm::Instruction::SExt: {
    const llvm::Value *op0 = I.getOperand(0);
    if (!isInt || !op0->getType()->isIntegerTy())
      return ExplicitValue::top();
    const unsigned srcBw = op0->getType()->getIntegerBitWidth();
    if (srcBw == 0 || bw <= srcBw)
      return ExplicitValue::top();
    if (const auto sa = getConst(state, op0).toAPInt(srcBw))
      return ExplicitValue::constant(sa->sext(bw));
    return ExplicitValue::top();
  }
  case llvm::Instruction::BitCast: {
    const llvm::Value *op0 = I.getOperand(0);
    if ((op0->getType()->isIntegerTy() && isInt &&
         op0->getType()->getIntegerBitWidth() == bw) ||
        (op0->getType()->isPointerTy() && I.getType()->isPointerTy()))
      return getConst(state, op0);
    return ExplicitValue::top();
  }
  case llvm::Instruction::PtrToInt: {
    const llvm::Value *op0 = I.getOperand(0);
    if (!isInt || !op0->getType()->isPointerTy())
      return ExplicitValue::top();
    const ExplicitValue src = getConst(state, op0);
    if (src.isTop() || src.isBottom())
      return src;
    const unsigned ptrBw =
        pointerBitWidth(op0->getType(), moduleForInstruction(I));
    if (const auto ptrAP = src.toAPInt(ptrBw))
      return ExplicitValue::constant(ptrAP->zextOrTrunc(bw));
    return ExplicitValue::top();
  }
  case llvm::Instruction::IntToPtr: {
    const llvm::Value *op0 = I.getOperand(0);
    if (!I.getType()->isPointerTy() || !op0->getType()->isIntegerTy())
      return ExplicitValue::top();
    const ExplicitValue src = getConst(state, op0);
    if (src.isTop() || src.isBottom())
      return src;
    const unsigned srcBw = op0->getType()->getIntegerBitWidth();
    const unsigned ptrBw =
        pointerBitWidth(I.getType(), moduleForInstruction(I));
    if (const auto intAP = src.toAPInt(srcBw))
      return ExplicitValue::constant(intAP->zextOrTrunc(ptrBw));
    return ExplicitValue::top();
  }
  case llvm::Instruction::And: {
    if (!isInt)
      return ExplicitValue::top();
    const ExplicitValue L = getConst(state, I.getOperand(0));
    const ExplicitValue R = getConst(state, I.getOperand(1));
    const auto la = L.toAPInt(bw);
    const auto ra = R.toAPInt(bw);
    if ((la && la->isZero()) || (ra && ra->isZero()))
      return ExplicitValue::constant(llvm::APInt(bw, 0));
    if (la && la->isAllOnes())
      return R;
    if (ra && ra->isAllOnes())
      return L;
    if (la && ra)
      return ExplicitValue::constant(*la & *ra);
    return ExplicitValue::top();
  }
  case llvm::Instruction::Or: {
    if (!isInt)
      return ExplicitValue::top();
    const ExplicitValue L = getConst(state, I.getOperand(0));
    const ExplicitValue R = getConst(state, I.getOperand(1));
    const auto la = L.toAPInt(bw);
    const auto ra = R.toAPInt(bw);
    if ((la && la->isAllOnes()) || (ra && ra->isAllOnes()))
      return ExplicitValue::constant(llvm::APInt::getAllOnes(bw));
    if (la && la->isZero())
      return R;
    if (ra && ra->isZero())
      return L;
    if (la && ra)
      return ExplicitValue::constant(*la | *ra);
    return ExplicitValue::top();
  }
  case llvm::Instruction::Xor: {
    if (!isInt)
      return ExplicitValue::top();
    if (I.getOperand(0) == I.getOperand(1) &&
        !isUndefOrPoison(I.getOperand(0)))
      return ExplicitValue::constant(llvm::APInt(bw, 0));
    const ExplicitValue L = getConst(state, I.getOperand(0));
    const ExplicitValue R = getConst(state, I.getOperand(1));
    const auto la = L.toAPInt(bw);
    const auto ra = R.toAPInt(bw);
    if (la && la->isZero())
      return R;
    if (ra && ra->isZero())
      return L;
    if (la && ra)
      return ExplicitValue::constant(*la ^ *ra);
    return ExplicitValue::top();
  }
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
  case llvm::Instruction::AShr: {
    if (!isInt)
      return ExplicitValue::top();
    const ExplicitValue L = getConst(state, I.getOperand(0));
    const auto la = L.toAPInt(bw);
    const auto ra = getConst(state, I.getOperand(1)).toAPInt(bw);
    if (ra) {
      if (ra->uge(bw))
        return ubOrTop(pruneOnUB);
      if (ra->isZero())
        return L;
      if (la) {
        if (I.getOpcode() == llvm::Instruction::Shl)
          return ExplicitValue::constant(la->shl(*ra));
        if (I.getOpcode() == llvm::Instruction::LShr)
          return ExplicitValue::constant(la->lshr(*ra));
        return ExplicitValue::constant(la->ashr(*ra));
      }
    }
    return ExplicitValue::top();
  }
  case llvm::Instruction::Freeze:
    // Freeze preserves a defined operand value; it only removes poison.
    return getConst(state, I.getOperand(0));
  case llvm::Instruction::ICmp: {
    const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
    if (!isInt || bw != 1)
      return ExplicitValue::top();
    const llvm::Value *op0 = Cmp->getOperand(0);
    const llvm::Value *op1 = Cmp->getOperand(1);
    const llvm::CmpInst::Predicate pred = Cmp->getPredicate();
    if (op0 == op1 && !isUndefOrPoison(op0) &&
        (op0->getType()->isIntegerTy() || op0->getType()->isPointerTy())) {
      switch (pred) {
      case llvm::CmpInst::ICMP_EQ:
      case llvm::CmpInst::ICMP_SLE:
      case llvm::CmpInst::ICMP_SGE:
      case llvm::CmpInst::ICMP_ULE:
      case llvm::CmpInst::ICMP_UGE:
        return ExplicitValue::constant(llvm::APInt(1, 1));
      case llvm::CmpInst::ICMP_NE:
      case llvm::CmpInst::ICMP_SLT:
      case llvm::CmpInst::ICMP_SGT:
      case llvm::CmpInst::ICMP_ULT:
      case llvm::CmpInst::ICMP_UGT:
        return ExplicitValue::constant(llvm::APInt(1, 0));
      default:
        return ExplicitValue::top();
      }
    }
    unsigned opBw = 0;
    if (op0->getType()->isIntegerTy())
      opBw = op0->getType()->getIntegerBitWidth();
    else if (op0->getType()->isPointerTy())
      opBw = pointerBitWidth(op0->getType(), moduleForInstruction(I));
    if (opBw == 0)
      return ExplicitValue::top();
    const auto la = getConst(state, op0).toAPInt(opBw);
    const auto ra = getConst(state, op1).toAPInt(opBw);
    if (la && ra) {
      return ExplicitValue::constant(
          llvm::APInt(1, evaluateAPIntPredicate(pred, *la, *ra) ? 1u : 0u));
    }
    return ExplicitValue::top();
  }
  case llvm::Instruction::PHI: {
    auto *Phi = llvm::cast<llvm::PHINode>(&I);
    if (Phi->getNumIncomingValues() == 0)
      return ExplicitValue::top();
    ExplicitValue acc = getConst(state, Phi->getIncomingValue(0));
    for (unsigned i = 1, e = Phi->getNumIncomingValues(); i < e; ++i)
      acc = acc.join(getConst(state, Phi->getIncomingValue(i)));
    return acc;
  }
  case llvm::Instruction::Select: {
    auto C = getConst(state, I.getOperand(0));
    auto T = getConst(state, I.getOperand(1));
    auto F = getConst(state, I.getOperand(2));
    if (!C.isTop() && !C.isBottom())
      return !C.isZero() ? T : F;
    return T.join(F);
  }
  default:
    return ExplicitValue::top();
  }
}

const HeapRegionOracle * ExplicitValueDomain::resolveOracle(const llvm::Module *M) const {
  if (oracle_)
    return oracle_;
  if (!aliasAnalysis_ || !M)
    return nullptr;
  if (!ownedOracle_ || ownedOracleModule_ != M) {
    ownedOracle_ = std::make_shared<HeapRegionOracle>(*M, aliasAnalysis_);
    ownedOracleModule_ = M;
  }
  return ownedOracle_.get();
}

} // namespace sifa
} // namespace lotus
