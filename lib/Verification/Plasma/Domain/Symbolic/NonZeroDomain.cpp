//===-- Verification/Plasma/Domain/Symbolic/NonZeroDomain.cpp ---------------------===//
//
// Out-of-line implementations for NonZeroDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"

#include "llvm/IR/IntrinsicInst.h"

#include <limits>
#include <optional>

namespace lotus {
namespace plasma {

namespace {

bool isUndefOrPoison(const llvm::Value *v) {
  return !v || llvm::isa<llvm::UndefValue>(v) ||
         llvm::isa<llvm::PoisonValue>(v);
}

bool isAllOnesConstant(const llvm::Value *v) {
  if (const auto *C = llvm::dyn_cast_or_null<llvm::ConstantInt>(v))
    return C->getValue().isAllOnes();
  return false;
}

bool isOneConstant(const llvm::Value *v) {
  if (const auto *C = llvm::dyn_cast_or_null<llvm::ConstantInt>(v))
    return C->isOne();
  return false;
}

const llvm::Module *moduleForInstruction(const llvm::Instruction &I) {
  if (const auto *BB = I.getParent())
    if (const auto *F = BB->getParent())
      return F->getParent();
  return nullptr;
}

bool factsEqualIgnoringTop(const NonZeroState::Map &a,
                           const NonZeroState::Map &b) {
  for (const auto &kv : a) {
    if (kv.second == NonZeroFact::Top)
      continue;
    auto it = b.find(kv.first);
    if (it == b.end() || it->second != kv.second)
      return false;
  }
  for (const auto &kv : b) {
    if (kv.second == NonZeroFact::Top)
      continue;
    auto it = a.find(kv.first);
    if (it == a.end() || it->second != kv.second)
      return false;
  }
  return true;
}

} // namespace

void NonZeroState::setBottom(bool b) {
  isBottom_ = b;
  if (b) {
    facts_.clear();
    regionMemory_.clear();
    zeroInitRegions_.clear();
  }
}

NonZeroFact NonZeroState::literalFact(const llvm::Value *v) {
  if (!v)
    return NonZeroFact::Top;
  if (const auto *integer = llvm::dyn_cast<llvm::ConstantInt>(v))
    return integer->isZero() ? NonZeroFact::Zero : NonZeroFact::NonZero;
  if (const auto *null = llvm::dyn_cast<llvm::ConstantPointerNull>(v))
    return null->getType()->getPointerAddressSpace() == 0 ? NonZeroFact::Zero
                                                        : NonZeroFact::Top;
  return NonZeroFact::Top;
}

NonZeroFact NonZeroState::get(const llvm::Value *v) const {
  if (isBottom_)
    return NonZeroFact::Top;
  const auto &m = facts_.read();
  auto it = m.find(v);
  return (it == m.end()) ? NonZeroFact::Top : it->second;
}

void NonZeroState::set(const llvm::Value *v, NonZeroFact f) {
  if (!v || isBottom_)
    return;
  if (f == NonZeroFact::Top) {
    const auto &m = facts_.read();
    if (m.find(v) == m.end())
      return;
    if (m.size() == 1) {
      facts_.clear();
      return;
    }
    facts_.write().erase(v);
  } else {
    const auto &m = facts_.read();
    auto it = m.find(v);
    if (it != m.end() && it->second == f)
      return;
    facts_.write()[v] = f;
  }
}

bool NonZeroState::operator==(const NonZeroState &rhs) const {
  if (isBottom_ || rhs.isBottom_)
    return isBottom_ == rhs.isBottom_;
  return (facts_.sameBacking(rhs.facts_) ||
          factsEqualIgnoringTop(facts_.read(), rhs.facts_.read())) &&
         regionMemory_ == rhs.regionMemory_ &&
         zeroInitRegions_ == rhs.zeroInitRegions_;
}

NonZeroState NonZeroState::meet(const NonZeroState &other) const {
  if (isBottom_ || other.isBottom_)
    return NonZeroState(true);
  if (facts_.sameBacking(other.facts_) &&
      regionMemory_.sameBacking(other.regionMemory_) &&
      zeroInitRegions_.sameBacking(other.zeroInitRegions_) &&
      zeroInitRegions_.empty())
    return *this;
  bool conflict = false;
  auto intersect = [&](NonZeroFact a, NonZeroFact b) {
    if (a == NonZeroFact::Top)
      return b;
    if (b == NonZeroFact::Top || a == b)
      return a;
    conflict = true;
    return NonZeroFact::Top;
  };
  NonZeroState out;
  if (facts_.sameBacking(other.facts_)) {
    out.facts_ = facts_;
  } else if (facts_.empty()) {
    out.facts_ = other.facts_;
  } else if (other.facts_.empty()) {
    out.facts_ = facts_;
  } else {
    out.facts_ = facts_;
    for (const auto &entry : other.facts_.read()) {
      out.set(entry.first, intersect(out.get(entry.first), entry.second));
      if (conflict || out.isBottom_)
        return NonZeroState(true);
    }
  }
  if (zeroInitRegions_.sameBacking(other.zeroInitRegions_)) {
    out.zeroInitRegions_ = zeroInitRegions_;
  } else if (zeroInitRegions_.empty()) {
    out.zeroInitRegions_ = other.zeroInitRegions_;
  } else if (other.zeroInitRegions_.empty()) {
    out.zeroInitRegions_ = zeroInitRegions_;
  } else {
    out.zeroInitRegions_ = zeroInitRegions_;
    out.zeroInitRegions().insert(other.zeroInitRegions().begin(),
                                 other.zeroInitRegions().end());
  }
  if (regionMemory_.sameBacking(other.regionMemory_)) {
    out.regionMemory_ = regionMemory_;
  } else if (regionMemory_.empty()) {
    out.regionMemory_ = other.regionMemory_;
  } else if (other.regionMemory_.empty()) {
    out.regionMemory_ = regionMemory_;
  } else {
    out.regionMemory_ = regionMemory_;
    out.regionMemory().meetWithFn(other.regionMemory(), intersect);
  }
  if (!out.zeroInitRegions_.empty()) {
    for (const auto &entry : out.regionMemory().entries())
      if (out.zeroInitRegions().count(entry.first.regionId))
        intersect(entry.second, NonZeroFact::Zero);
    for (const auto &entry : out.regionMemory().smashedEntries())
      if (out.zeroInitRegions().count(entry.first))
        intersect(entry.second.val, NonZeroFact::Zero);
  }
  return conflict ? NonZeroState(true) : out;
}

void NonZeroState::project(const std::set<const llvm::Value *> &keep) {
  if (facts_.empty())
    return;
  bool anyErase = false;
  for (const auto &entry : facts_.read()) {
    if (!llvm::isa<llvm::Constant>(entry.first) && !keep.count(entry.first)) {
      anyErase = true;
      break;
    }
  }
  if (!anyErase)
    return;
  auto &m = facts_.write();
  for (auto it = m.begin(); it != m.end();) {
    if (!llvm::isa<llvm::Constant>(it->first) && !keep.count(it->first))
      m.erase(it++);
    else
      ++it;
  }
}

void NonZeroState::rename(const std::map<const llvm::Value *, const llvm::Value *> &names) {
  std::set<const llvm::Value *> targets;
  for (const auto &entry : names) {
    requireVariable(entry.first);
    requireVariable(entry.second);
    if (entry.first->getType() != entry.second->getType() ||
        !targets.insert(entry.second).second)
      throw std::invalid_argument(
          "Nonzero renaming must be injective and preserve types");
  }
  if (isBottom_ || names.empty())
    return;
  const CowStorage<Map> before = facts_;
  for (const auto &entry : names) {
    set(entry.first, NonZeroFact::Top);
    set(entry.second, NonZeroFact::Top);
  }
  const auto &beforeRaw = before.read();
  for (const auto &entry : names) {
    const auto value = beforeRaw.find(entry.first);
    set(entry.second,
        value == beforeRaw.end() ? NonZeroFact::Top : value->second);
  }
}

void NonZeroState::expand(const llvm::Value *var, const llvm::Value *newVar) {
  domain_transform::validateExpandPair(var, newVar, true);
  if (isBottom_ || var == newVar)
    return;
  forget(newVar);
  const NonZeroFact f = get(var);
  if (f != NonZeroFact::Top)
    set(newVar, f);
}

void NonZeroState::minimize() {
  if (isBottom_) {
    facts_.clear();
    regionMemory_.clear();
    zeroInitRegions_.clear();
    return;
  }
  if (!facts_.empty()) {
    bool hasTop = false;
    for (const auto &entry : facts_.read()) {
      if (entry.second == NonZeroFact::Top) {
        hasTop = true;
        break;
      }
    }
    if (hasTop) {
      domain_transform::pruneExplicitTop(
          facts_.write(),
          [](NonZeroFact f) { return f == NonZeroFact::Top; });
      if (facts_.empty())
        facts_.clear();
    }
  }
}

void NonZeroState::assignCopy(const llvm::Value *destination, const llvm::Value *source) {
  requireVariable(destination);
  if (!source || destination->getType() != source->getType())
    throw std::invalid_argument("Nonzero copy must preserve types");
  if (!isBottom_) {
    // Generic copy treats LLVM values as mutable names. Only literal
    // constants contribute facts not already present in the input state.
    if (llvm::isa<llvm::UndefValue>(source) ||
        llvm::isa<llvm::PoisonValue>(source)) {
      set(destination, NonZeroFact::Top);
      return;
    }
    const bool literal = llvm::isa<llvm::ConstantInt>(source) ||
                         llvm::isa<llvm::ConstantPointerNull>(source);
    const auto value = literal ? literalFact(source) : get(source);
    set(destination, value);
  }
}

bool NonZeroDomain::leq(const State &a, const State &b) const {
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  if (!a.facts_.sameBacking(b.facts_)) {
    const auto &af = a.facts();
    const auto &bf = b.facts();
    if (af.size() < bf.size())
      return false;
    for (const auto &kv : bf) {
      auto it = af.find(kv.first);
      if (it == af.end() || it->second != kv.second)
        return false;
    }
  }
  if (!a.regionMemory_.sameBacking(b.regionMemory_) &&
      !a.regionMemory().leq(b.regionMemory()))
    return false;
  if (!a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    if (a.zeroInitRegions().size() < b.zeroInitRegions().size())
      return false;
    for (uint32_t z : b.zeroInitRegions()) {
      if (a.zeroInitRegions().count(z) == 0)
        return false;
    }
  }
  return true;
}

NonZeroDomain::State NonZeroDomain::join(const State &a, const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  if (a.facts_.sameBacking(b.facts_) &&
      a.regionMemory_.sameBacking(b.regionMemory_) &&
      a.zeroInitRegions_.sameBacking(b.zeroInitRegions_))
    return a;
  State out(false);
  if (a.facts_.sameBacking(b.facts_)) {
    out.facts_ = a.facts_;
  } else if (!a.facts_.empty() && !b.facts_.empty()) {
    const auto &af = a.facts();
    const auto &bf = b.facts();
    const auto &smallF = (af.size() <= bf.size()) ? af : bf;
    const auto &largeF = (&smallF == &af) ? bf : af;
    NonZeroState::Map *of = nullptr;
    for (const auto &kv : smallF) {
      auto it = largeF.find(kv.first);
      if (it != largeF.end() && it->second == kv.second) {
        if (!of) {
          of = &out.facts_.write();
          of->reserve(smallF.size());
        }
        of->try_emplace(kv.first, kv.second);
      }
    }
  }
  if (a.regionMemory_.sameBacking(b.regionMemory_)) {
    out.regionMemory_ = a.regionMemory_;
  } else if (!a.regionMemory_.empty() && !b.regionMemory_.empty()) {
    out.regionMemory_ = a.regionMemory_;
    out.regionMemory().joinWith(b.regionMemory());
  }
  if (a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    out.zeroInitRegions_ = a.zeroInitRegions_;
  } else if (!a.zeroInitRegions_.empty() && !b.zeroInitRegions_.empty()) {
    for (uint32_t z : a.zeroInitRegions()) {
      if (b.zeroInitRegions().count(z) != 0)
        out.zeroInitRegions().insert(z);
    }
  }
  return out;
}

std::vector<const llvm::Value *> NonZeroDomain::trackedVariables(const State &s) {
  std::vector<const llvm::Value *> variables;
  for (const auto &entry : s.facts())
    if (!llvm::isa<llvm::Constant>(entry.first))
      variables.push_back(entry.first);
  return variables;
}

NonZeroDomain::State NonZeroDomain::rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  s.rename(names);
  return s;
}

NonZeroFact NonZeroDomain::queryFact(const State &state, const llvm::Value *v) {
  if (!v || state.isBottom())
    return NonZeroFact::Top;
  const NonZeroFact stored = state.get(v);
  return stored == NonZeroFact::Top ? intrinsicFact(v) : stored;
}

NonZeroDomain::State NonZeroDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                                        const State &in) const {
  return applyBlockWiseHavoc(bb, in, nullptr, nullptr);
}

NonZeroDomain::State NonZeroDomain::applyBlockWiseHavoc(
    llvm::BasicBlock *bb, const State &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || !bb)
    return in;
  State out = in;
  const llvm::Function &F = *bb->getParent();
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
  auto isHandledAtomicWrite = [&](const llvm::Instruction &I) -> bool {
    if (!O)
      return false;
    if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      llvm::Type *valTy = RMW->getValOperand()->getType();
      return valTy && valTy->isSized() &&
             !dl.getTypeStoreSize(valTy).isScalable();
    }
    if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      llvm::Type *valTy = CX->getNewValOperand()->getType();
      return valTy && valTy->isSized() &&
             !dl.getTypeStoreSize(valTy).isScalable();
    }
    return false;
  };
  auto it = segmentStart ? segmentStart->getIterator() : bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;
  for (; it != bb->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    const bool handledAtomic = isHandledAtomicWrite(I);
    if (!handledAtomic && needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.regionMemory_.clear();
      out.zeroInitRegions_.clear();
    }
    if (O) {
      if (handledAtomic) {
        const llvm::Value *ptrOp = nullptr;
        llvm::Type *valTy = nullptr;
        if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
          ptrOp = RMW->getPointerOperand();
          valTy = RMW->getValOperand()->getType();
        } else {
          const auto *CX = llvm::cast<llvm::AtomicCmpXchgInst>(&I);
          ptrOp = CX->getPointerOperand();
          valTy = CX->getNewValOperand()->getType();
        }
        const uint64_t accessBytes = dl.getTypeStoreSize(valTy).getFixedSize();
        ResolvedAccess ra = O->resolveAccess(F, &I, ptrOp, accessBytes, valTy);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          for (const RegionKey &rk : ra.targets)
            out.zeroInitRegions().erase(rk.regionId);
          out.regionMemory().havocRegions(ra.targets);
        } else if (ra.kind != AccessResolutionKind::NullOnly) {
          havocNonConfined();
        }
      } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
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
      out.set(&I, NonZeroFact::Top);
  }
  return out;
}

NonZeroDomain::State NonZeroDomain::post(const Transition &t, const State &in) const {
  if (in.isBottom())
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;

  if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)) {
    State out = applyBlockWiseHavoc(t.source, in, t.segmentStart, t.stopBefore);
    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }

  State out = in;
  const llvm::Function &F = *t.source->getParent();
  const HeapRegionOracle *O = resolveOracle(F.getParent());
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();
  const bool nullPtrIsDefined = refineOnDereference_ ? F.nullPointerIsDefined() : false;
  auto havocNonConfined = [&]() {
    if (!O) {
      if (!out.regionMemory_.empty())
        out.regionMemory_.clear();
      if (!out.zeroInitRegions_.empty())
        out.zeroInitRegions_.clear();
      return;
    }
    if (!out.regionMemory_.empty()) {
      out.regionMemory().eraseIf([&](const RegionKey &k) {
        return !O->isStrictlyLocalTo(k.regionId, F);
      });
    }
    if (!out.zeroInitRegions_.empty()) {
      bool any = false;
      for (uint32_t z : out.zeroInitRegions_.read()) {
        if (!O->isStrictlyLocalTo(z, F)) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &zr = out.zeroInitRegions();
        for (auto zit = zr.begin(); zit != zr.end();) {
          if (!O->isStrictlyLocalTo(*zit, F))
            zit = zr.erase(zit);
          else
            ++zit;
        }
      }
    }
  };
  auto isHandledAtomicWrite = [&](const llvm::Instruction &I) -> bool {
    if (!O)
      return false;
    if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      llvm::Type *valTy = RMW->getValOperand()->getType();
      return valTy && valTy->isSized() &&
             !dl.getTypeStoreSize(valTy).isScalable();
    }
    if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      llvm::Type *valTy = CX->getNewValOperand()->getType();
      return valTy && valTy->isSized() &&
             !dl.getTypeStoreSize(valTy).isScalable();
    }
    return false;
  };
  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O)
      return;
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      havocNonConfined();
    } else if (!eff.modifiedRegions.empty()) {
      out.regionMemory().havocRegions(eff.modifiedRegions);
      for (const RegionKey &mk : eff.modifiedRegions)
        out.zeroInitRegions().erase(mk.regionId);
    }
    if (eff.updatesOptind && eff.optindRegion) {
      out.regionMemory().strongUpdate(*eff.optindRegion,
                                      NonZeroFact::NonZero);
    }
    if (eff.returnsZeroInitialized && CB.getType()->isPointerTy()) {
      ResolvedAccess ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          ra.targets.size() == 1 && !ra.targets.front().isSummary)
        out.zeroInitRegions().insert(ra.targets.front().regionId);
    }
    if (CB.getType()->isPointerTy()) {
      const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
      if (!pof.mayBeNull) {
        out.set(&CB, NonZeroFact::NonZero);
      } else if (eff.returnsAliasToArg0 && !eff.returnsArg0OrNull &&
                 CB.arg_size() >= 1) {
        out.set(&CB, queryFact(out, CB.getArgOperand(0)));
      } else {
        out.set(&CB, NonZeroFact::Top);
      }
    } else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64) {
      if ((eff.returnIntMin && *eff.returnIntMin >= 1) ||
          (eff.returnIntMax && *eff.returnIntMax <= -1)) {
        out.set(&CB, NonZeroFact::NonZero);
      } else if (eff.returnIntMin && eff.returnIntMax &&
                 *eff.returnIntMin == 0 && *eff.returnIntMax == 0) {
        out.set(&CB, NonZeroFact::Zero);
      } else {
        out.set(&CB, NonZeroFact::Top);
      }
    }
  };

  auto it =
      t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    const bool handledAtomic = O && isHandledAtomicWrite(I);
    if (!handledAtomic &&
        (!out.regionMemory_.empty() || !out.zeroInitRegions_.empty()) &&
        needsConservativeMemoryHavoc(I, O != nullptr)) {
      if (!out.regionMemory_.empty())
        out.regionMemory_.clear();
      if (!out.zeroInitRegions_.empty())
        out.zeroInitRegions_.clear();
    }
    if (handledAtomic) {
      const llvm::Value *ptrOp = nullptr;
      llvm::Type *valTy = nullptr;
      if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
        ptrOp = RMW->getPointerOperand();
        valTy = RMW->getValOperand()->getType();
      } else {
        const auto *CX = llvm::cast<llvm::AtomicCmpXchgInst>(&I);
        ptrOp = CX->getPointerOperand();
        valTy = CX->getNewValOperand()->getType();
      }
      const uint64_t accessBytes = dl.getTypeStoreSize(valTy).getFixedSize();
      ResolvedAccess ra = O->resolveAccess(F, &I, ptrOp, accessBytes, valTy);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          !ra.targets.empty()) {
        for (const RegionKey &rk : ra.targets)
          out.zeroInitRegions().erase(rk.regionId);
        out.regionMemory().havocRegions(ra.targets);
      } else if (ra.kind != AccessResolutionKind::NullOnly) {
        havocNonConfined();
      }
      if (I.getType()->isIntegerTy() || I.getType()->isPointerTy())
        out.set(&I, NonZeroFact::Top);
      continue;
    }
    if (I.getType()->isVoidTy()) {
      if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        if (O) {
          llvm::Type *valTy = SI->getValueOperand()->getType();
          const auto ts = dl.getTypeStoreSize(valTy);
          if (!ts.isScalable()) {
            const NonZeroFact vf = SI->isVolatile()
                                       ? NonZeroFact::Top
                                       : queryFact(out, SI->getValueOperand());
            ResolvedAccess ra = O->resolveAccess(
                F, &I, SI->getPointerOperand(), ts.getFixedSize(), valTy);
            recoverExactAccessOffsets(ra, SI->getPointerOperand(), O, &dl);
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets)
                out.zeroInitRegions().erase(rk.regionId);
              out.regionMemory().store(ra.targets, vf);
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              havocNonConfined();
            }
          }
        }
        if (refineOnDereference_ && !nullPtrIsDefined)
          refineDereferencedPointer(out, SI->getPointerOperand(), F);
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (O) {
          if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(CB)) {
            if (!MSI->isVolatile()) {
              std::optional<uint64_t> setLen;
              if (const auto *CI =
                      llvm::dyn_cast<llvm::ConstantInt>(MSI->getLength())) {
                if (!CI->isNegative() && CI->getValue().getActiveBits() <= 63)
                  setLen = CI->getZExtValue();
              }
              ResolvedAccess ra = O->resolveAccess(
                  F, &I, MSI->getRawDest(), setLen.value_or(0), nullptr);
              if (ra.kind == AccessResolutionKind::Unknown) {
                havocNonConfined();
              } else if (ra.kind == AccessResolutionKind::ExactTargets &&
                         !ra.targets.empty()) {
                const bool isZeroByte =
                    (queryFact(out, MSI->getValue()) == NonZeroFact::Zero);
                if (ra.targets.size() == 1 && ra.targets.front().isValid()) {
                  const RegionKey &dstKey = ra.targets.front();
                  const uint32_t rid = dstKey.regionId;
                  const bool wasZeroInit =
                      out.zeroInitRegions().count(rid) != 0;
                  if (dstKey.offset >= 0 && setLen && *setLen > 0) {
                    out.regionMemory().havocRegions(
                        {RegionKey{rid, dstKey.offset, *setLen,
                                   dstKey.isSummary}});
                    if (isZeroByte && wasZeroInit) {
                      out.regionMemory().setSmashed(rid, NonZeroFact::Zero, 0);
                    } else {
                      out.zeroInitRegions().erase(rid);
                    }
                  } else {
                    out.regionMemory().havocRegionId(rid);
                    out.zeroInitRegions().erase(rid);
                  }
                  if (dstKey.offset == 0 && O->isSingleLiveObjectRegion(rid) &&
                      setLen && isZeroByte) {
                    if (auto objSz = O->getConstantObjectSizeBytes(rid);
                        objSz && *setLen >= *objSz) {
                      out.regionMemory().setSmashed(rid, NonZeroFact::Zero, 0);
                      out.zeroInitRegions().insert(rid);
                    }
                  }
                } else {
                  for (const RegionKey &rk : ra.targets) {
                    out.regionMemory().havocRegionId(rk.regionId);
                    out.zeroInitRegions().erase(rk.regionId);
                  }
                }
              }
            } else {
              applyCallEffect(*MSI);
            }
            continue;
          }
          if (const auto *MTI = llvm::dyn_cast<llvm::MemTransferInst>(CB)) {
            bool handled = false;
            if (!MTI->isVolatile()) {
              std::optional<uint64_t> copyLen;
              if (const auto *CI =
                      llvm::dyn_cast<llvm::ConstantInt>(MTI->getLength())) {
                if (!CI->isNegative() && CI->getValue().getActiveBits() <= 63 &&
                    !CI->isZero())
                  copyLen = CI->getZExtValue();
              }
              if (copyLen && *copyLen > 0) {
                const uint64_t N = *copyLen;
                ResolvedAccess dstRA =
                    O->resolveAccess(F, &I, MTI->getRawDest(), N, nullptr);
                ResolvedAccess srcRA =
                    O->resolveAccess(F, &I, MTI->getRawSource(), N, nullptr);
                recoverExactAccessOffsets(dstRA, MTI->getRawDest(), O, &dl);
                recoverExactAccessOffsets(srcRA, MTI->getRawSource(), O, &dl);
                if (dstRA.kind == AccessResolutionKind::ExactTargets &&
                    srcRA.kind == AccessResolutionKind::ExactTargets &&
                    dstRA.targets.size() == 1 && srcRA.targets.size() == 1) {
                  const RegionKey &dstKey = dstRA.targets.front();
                  const RegionKey &srcKey = srcRA.targets.front();
                  if (dstKey.isValid() && srcKey.isValid() &&
                      dstKey.offset >= 0 && srcKey.offset >= 0) {
                    const uint32_t dstRegion = dstKey.regionId;
                    const int64_t dstOff = dstKey.offset;
                    const uint32_t srcRegion = srcKey.regionId;
                    const int64_t srcOff = srcKey.offset;
                    const bool dstMustAlias = !dstKey.isSummary;
                    const __int128 srcLo = srcOff;
                    const __int128 srcHi = srcLo + static_cast<__int128>(N);

                    std::vector<std::pair<RegionKey, NonZeroFact>> snapped;
                    for (const auto &entry : out.regionMemory().entries()) {
                      const RegionKey &k = entry.first;
                      if (k.regionId != srcRegion || k.isWholeObject())
                        continue;
                      const __int128 cLo = k.offset;
                      const __int128 cHi = cLo + static_cast<__int128>(k.size);
                      if (cLo >= srcLo && cHi <= srcHi) {
                        const NonZeroFact f = out.regionMemory().lookup(k);
                        if (f != NonZeroFact::Top)
                          snapped.emplace_back(k, f);
                      }
                    }
                    const bool srcWasZeroInit =
                        out.zeroInitRegions().count(srcRegion) != 0;
                    const bool dstWasZeroInit =
                        out.zeroInitRegions().count(dstRegion) != 0;

                    std::vector<std::pair<RegionKey, NonZeroFact>> dstWeak;
                    if (!dstMustAlias) {
                      for (const auto &item : snapped) {
                        const __int128 newOff128 =
                            static_cast<__int128>(dstOff) +
                            (static_cast<__int128>(item.first.offset) - srcLo);
                        if (newOff128 < 0 ||
                            newOff128 >
                                static_cast<__int128>(
                                    std::numeric_limits<int64_t>::max()))
                          continue;
                        RegionKey dk{dstRegion,
                                     static_cast<int64_t>(newOff128),
                                     item.first.size, true};
                        NonZeroFact joined = joinFacts(
                            out.regionMemory().lookup(dk), item.second);
                        if (joined != NonZeroFact::Top)
                          dstWeak.emplace_back(dk, joined);
                      }
                    }

                    const RegionKey dstRange{dstRegion, dstOff, N,
                                             !dstMustAlias};
                    out.regionMemory().havocRegions({dstRange});
                    if (!(srcWasZeroInit && dstWasZeroInit))
                      out.zeroInitRegions().erase(dstRegion);

                    if (srcWasZeroInit && dstMustAlias) {
                      if (dstOff == 0 &&
                          O->isSingleLiveObjectRegion(dstRegion)) {
                        if (auto objSz =
                                O->getConstantObjectSizeBytes(dstRegion);
                            objSz && N >= *objSz) {
                          out.regionMemory().setSmashed(dstRegion,
                                                        NonZeroFact::Zero, 0);
                          out.zeroInitRegions().insert(dstRegion);
                        } else if (dstWasZeroInit) {
                          out.regionMemory().setSmashed(dstRegion,
                                                        NonZeroFact::Zero, 0);
                        }
                      } else if (dstWasZeroInit) {
                        out.regionMemory().setSmashed(dstRegion,
                                                      NonZeroFact::Zero, 0);
                      }
                    } else if (srcWasZeroInit && dstWasZeroInit) {
                      out.regionMemory().setSmashed(dstRegion,
                                                    NonZeroFact::Zero, 0);
                    }

                    if (dstMustAlias) {
                      for (const auto &item : snapped) {
                        const __int128 newOff128 =
                            static_cast<__int128>(dstOff) +
                            (static_cast<__int128>(item.first.offset) - srcLo);
                        if (newOff128 < 0 ||
                            newOff128 >
                                static_cast<__int128>(
                                    std::numeric_limits<int64_t>::max()))
                          continue;
                        RegionKey dk{dstRegion,
                                     static_cast<int64_t>(newOff128),
                                     item.first.size, false};
                        out.regionMemory().strongUpdate(dk, item.second);
                      }
                    } else {
                      for (const auto &item : dstWeak)
                        out.regionMemory().strongUpdate(item.first,
                                                        item.second);
                    }
                    handled = true;
                  }
                }
              }
            }
            if (!handled)
              applyCallEffect(*MTI);
            continue;
          }
        }
        bool isAssume = false;
        const llvm::Function *callee = CB->getCalledFunction();
        if (!callee && CB->getCalledOperand())
          callee = llvm::dyn_cast<llvm::Function>(
              CB->getCalledOperand()->stripPointerCasts());
        if (callee && CB->arg_size() >= 1) {
          if (callee->getIntrinsicID() == llvm::Intrinsic::assume) {
            isAssume = true;
          } else {
            llvm::StringRef cname = callee->getName();
            isAssume =
                (cname == "__VERIFIER_assume" || cname == "__CPROVER_assume");
          }
          if (isAssume) {
            out = refineForCondition(std::move(out), CB->getArgOperand(0), true);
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
      if (O && llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          out.regionMemory().havocRegionId(ra.targets.front().regionId);
          out.zeroInitRegions().erase(ra.targets.front().regionId);
        }
        out.set(&I, NonZeroFact::NonZero);
      } else if (O && llvm::isa<llvm::LoadInst>(&I)) {
        const auto *LI = llvm::cast<llvm::LoadInst>(&I);
        const auto ts = dl.getTypeStoreSize(LI->getType());
        NonZeroFact loaded = NonZeroFact::Top;
        if (!LI->isVolatile() && !ts.isScalable()) {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, LI->getPointerOperand(), ts.getFixedSize(),
              LI->getType());
          recoverExactAccessOffsets(ra, LI->getPointerOperand(), O, &dl);
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            bool hasFirst = false;
            for (const RegionKey &k : ra.targets) {
              if (!k.isValid()) {
                loaded = NonZeroFact::Top;
                break;
              }
              NonZeroFact lf = out.regionMemory().lookup(k);
              if (lf == NonZeroFact::Top && k.offset >= 0 && k.size > 0) {
                if (out.zeroInitRegions().count(k.regionId) != 0) {
                  lf = NonZeroFact::Zero;
                } else if (auto init = O->lookupGlobalInitForRegion(
                               k, /*atProgramEntry=*/false, LI->getType())) {
                  if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                    lf = NonZeroFact::Zero;
                  } else if (init->kind ==
                             ConstantScalarInit::Kind::Pointer) {
                    const auto *GV =
                        llvm::dyn_cast_or_null<llvm::GlobalValue>(
                            init->ptrTarget);
                    if (GV && !GV->hasExternalWeakLinkage())
                      lf = NonZeroFact::NonZero;
                  } else if (init->kind ==
                             ConstantScalarInit::Kind::Integer) {
                    lf = init->intVal.isZero() ? NonZeroFact::Zero
                                               : NonZeroFact::NonZero;
                  }
                }
              }
              loaded = hasFirst ? joinFacts(loaded, lf) : lf;
              hasFirst = true;
              if (loaded == NonZeroFact::Top)
                break;
            }
          }
        }
        out.set(&I, loaded);
      } else {
        out.set(&I, transferInstruction(I, out));
      }
    }
    if (refineOnDereference_ && !nullPtrIsDefined) {
      if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I))
        refineDereferencedPointer(out, LI->getPointerOperand(), F);
    }
  }

  out = refineForTakenEdge(t, std::move(out));
  return applyIncomingPhis(t, std::move(out));
}

NonZeroDomain::State NonZeroDomain::postCall(const Transition &t,
                 const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Module *M =
      t.callee ? t.callee->getParent()
               : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  {
    const auto &cf = callerState.facts();
    if (!cf.empty()) {
      NonZeroState::Map *pf = nullptr;
      for (const auto &kv : cf) {
        if (!isFunctionLocalValue(caller, kv.first)) {
          if (!pf) {
            pf = &projected.facts_.write();
            pf->reserve(cf.size());
          }
          pf->try_emplace(kv.first, kv.second);
        }
      }
    }
  }
  projected.regionMemory_ = callerState.regionMemory_;
  projected.zeroInitRegions_ = callerState.zeroInitRegions_;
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
  unsigned actualIdx = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIdx >= t.call->arg_size())
      break;
    const NonZeroFact f =
        queryFact(callerState, t.call->getArgOperand(actualIdx));
    if (f != NonZeroFact::Top)
      projected.set(&formal, f);
    else if (formal.getType()->isPointerTy() &&
             (formal.hasNonNullAttr() ||
              formal.getDereferenceableBytes() > 0))
      projected.set(&formal, NonZeroFact::NonZero);
    ++actualIdx;
  }
  return projected;
}

NonZeroDomain::State NonZeroDomain::postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const HeapRegionOracle *O =
      callee ? resolveOracle(callee->getParent()) : oracle_;
  for (const auto &kv : calleeSummary.facts()) {
    if (!isFunctionLocalValue(callee, kv.first))
      out.set(kv.first, kv.second);
  }
  out.regionMemory_ = calleeSummary.regionMemory_;
  out.zeroInitRegions_ = calleeSummary.zeroInitRegions_;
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
  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    out.set(t.call, returnedFact(*callee, calleeSummary));
  }
  return out;
}

NonZeroFact NonZeroDomain::intrinsicFact(const llvm::Value *v) {
  if (!v)
    return NonZeroFact::Top;
  const auto literal = State::literalFact(v);
  if (literal != NonZeroFact::Top)
    return literal;
  if (llvm::isa<llvm::AllocaInst>(v))
    return NonZeroFact::NonZero;
  if (const auto *global = llvm::dyn_cast<llvm::GlobalValue>(v))
    return global->hasExternalWeakLinkage() ? NonZeroFact::Top
                                          : NonZeroFact::NonZero;
  if (const auto *argument = llvm::dyn_cast<llvm::Argument>(v))
    if (argument->getType()->isPointerTy() &&
        argument->getType()->getPointerAddressSpace() == 0 &&
        (argument->hasNonNullAttr() || argument->getDereferenceableBytes() > 0))
      return NonZeroFact::NonZero;
  return NonZeroFact::Top;
}

bool NonZeroDomain::isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V) {
  if (!F || !V)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
    return A->getParent() == F;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V))
    return BB->getParent() == F;
  return false;
}

NonZeroFact NonZeroDomain::transferInstruction(const llvm::Instruction &I,
                                         const State &state) {
  if (llvm::isa<llvm::AllocaInst>(&I))
    return NonZeroFact::NonZero;

  if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
    llvm::Type *srcTy = BC->getSrcTy();
    llvm::Type *dstTy = BC->getDestTy();
    if ((srcTy->isPointerTy() && dstTy->isPointerTy()) ||
        (srcTy->isIntegerTy() && dstTy->isIntegerTy())) {
      return queryFact(state, BC->getOperand(0));
    }
    return NonZeroFact::Top;
  }

  if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(&I))
    return queryFact(state, ZE->getOperand(0));
  if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(&I))
    return queryFact(state, SE->getOperand(0));

  if (const auto *TR = llvm::dyn_cast<llvm::TruncInst>(&I)) {
    return queryFact(state, TR->getOperand(0)) == NonZeroFact::Zero
               ? NonZeroFact::Zero
               : NonZeroFact::Top;
  }

  if (const auto *FI = llvm::dyn_cast<llvm::FreezeInst>(&I))
    return queryFact(state, FI->getOperand(0));

  if (const auto *P2I = llvm::dyn_cast<llvm::PtrToIntInst>(&I)) {
    const llvm::Value *src = P2I->getOperand(0);
    const NonZeroFact srcFact = queryFact(state, src);
    if (srcFact == NonZeroFact::Zero)
      return NonZeroFact::Zero;
    if (srcFact == NonZeroFact::NonZero &&
        src->getType()->isPointerTy() &&
        src->getType()->getPointerAddressSpace() == 0 &&
        P2I->getType()->isIntegerTy()) {
      if (const llvm::Module *M = moduleForInstruction(I)) {
        const unsigned ptrW = M->getDataLayout().getPointerTypeSizeInBits(
            src->getType());
        if (P2I->getType()->getIntegerBitWidth() >= ptrW)
          return NonZeroFact::NonZero;
      }
    }
    return NonZeroFact::Top;
  }

  if (const auto *I2P = llvm::dyn_cast<llvm::IntToPtrInst>(&I)) {
    const llvm::Value *src = I2P->getOperand(0);
    const NonZeroFact srcFact = queryFact(state, src);
    if (I2P->getType()->isPointerTy() &&
        I2P->getType()->getPointerAddressSpace() == 0) {
      if (srcFact == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      if (srcFact == NonZeroFact::NonZero && src->getType()->isIntegerTy()) {
        if (const llvm::Module *M = moduleForInstruction(I)) {
          const unsigned ptrW = M->getDataLayout().getPointerTypeSizeInBits(
              I2P->getType());
          if (src->getType()->getIntegerBitWidth() <= ptrW)
            return NonZeroFact::NonZero;
        }
      }
    }
    return NonZeroFact::Top;
  }

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
    if (!BO->getType()->isIntegerTy())
      return NonZeroFact::Top;
    const unsigned bw = BO->getType()->getIntegerBitWidth();
    const llvm::Value *op0 = BO->getOperand(0);
    const llvm::Value *op1 = BO->getOperand(1);
    const NonZeroFact f0 = queryFact(state, op0);
    const NonZeroFact f1 = queryFact(state, op1);
    const bool sameOp = op0 == op1 && !isUndefOrPoison(op0);
    switch (BO->getOpcode()) {
    case llvm::Instruction::Add:
      if (f0 == NonZeroFact::Zero)
        return f1;
      if (f1 == NonZeroFact::Zero)
        return f0;
      return NonZeroFact::Top;
    case llvm::Instruction::Sub:
      if (sameOp)
        return NonZeroFact::Zero;
      if (f1 == NonZeroFact::Zero)
        return f0;
      if (f0 == NonZeroFact::Zero && f1 == NonZeroFact::NonZero)
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    case llvm::Instruction::Mul:
      if (f0 == NonZeroFact::Zero || f1 == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      if (f0 == NonZeroFact::NonZero && f1 == NonZeroFact::NonZero) {
        const auto *OBO = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(BO);
        if (OBO && (OBO->hasNoSignedWrap() || OBO->hasNoUnsignedWrap()))
          return NonZeroFact::NonZero;
      }
      return NonZeroFact::Top;
    case llvm::Instruction::SDiv:
    case llvm::Instruction::UDiv:
      if (f0 == NonZeroFact::Zero && f1 == NonZeroFact::NonZero)
        return NonZeroFact::Zero;
      if (sameOp && f0 == NonZeroFact::NonZero)
        return NonZeroFact::NonZero;
      if (isOneConstant(op1) &&
          (BO->getOpcode() == llvm::Instruction::UDiv || bw > 1))
        return f0;
      return NonZeroFact::Top;
    case llvm::Instruction::SRem:
    case llvm::Instruction::URem:
      if (f0 == NonZeroFact::Zero && f1 == NonZeroFact::NonZero)
        return NonZeroFact::Zero;
      if (isOneConstant(op1) &&
          (BO->getOpcode() == llvm::Instruction::URem || bw > 1))
        return NonZeroFact::Zero;
      if (sameOp)
        return NonZeroFact::Zero;
      return NonZeroFact::Top;
    case llvm::Instruction::And:
      if (f0 == NonZeroFact::Zero || f1 == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      if (isAllOnesConstant(op0))
        return f1;
      if (isAllOnesConstant(op1))
        return f0;
      if (sameOp)
        return f0;
      return NonZeroFact::Top;
    case llvm::Instruction::Or:
      if (f0 == NonZeroFact::Zero)
        return f1;
      if (f1 == NonZeroFact::Zero)
        return f0;
      if (f0 == NonZeroFact::NonZero || f1 == NonZeroFact::NonZero)
        return NonZeroFact::NonZero;
      if (sameOp)
        return f0;
      return NonZeroFact::Top;
    case llvm::Instruction::Xor:
      if (sameOp)
        return NonZeroFact::Zero;
      if (f0 == NonZeroFact::Zero)
        return f1;
      if (f1 == NonZeroFact::Zero)
        return f0;
      return NonZeroFact::Top;
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr:
      if (f0 == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      if (f1 == NonZeroFact::Zero)
        return f0;
      return NonZeroFact::Top;
    default:
      return NonZeroFact::Top;
    }
  }

  if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
    const NonZeroFact baseFact = queryFact(state, GEP->getPointerOperand());
    if (GEP->isInBounds() && baseFact == NonZeroFact::NonZero &&
        GEP->getType()->getPointerAddressSpace() == 0) {
      return NonZeroFact::NonZero;
    }
    if (GEP->hasAllZeroIndices())
      return baseFact;
    return NonZeroFact::Top;
  }

  if (const auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
    const NonZeroFact cf = queryFact(state, Sel->getCondition());
    const NonZeroFact tf = queryFact(state, Sel->getTrueValue());
    const NonZeroFact ff = queryFact(state, Sel->getFalseValue());
    if (cf == NonZeroFact::NonZero)
      return tf;
    if (cf == NonZeroFact::Zero)
      return ff;
    return joinFacts(tf, ff);
  }

  if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
    if (Phi->getNumIncomingValues() == 0)
      return NonZeroFact::Top;
    NonZeroFact acc = queryFact(state, Phi->getIncomingValue(0));
    for (unsigned i = 1, e = Phi->getNumIncomingValues(); i < e; ++i) {
      acc = joinFacts(acc, queryFact(state, Phi->getIncomingValue(i)));
      if (acc == NonZeroFact::Top)
        break;
    }
    return acc;
  }

  if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
    if (!Cmp->getType()->isIntegerTy(1))
      return NonZeroFact::Top;
    const llvm::Value *lhs = Cmp->getOperand(0);
    const llvm::Value *rhs = Cmp->getOperand(1);
    const llvm::CmpInst::Predicate pred = Cmp->getPredicate();
    if (lhs == rhs && !isUndefOrPoison(lhs)) {
      switch (pred) {
      case llvm::CmpInst::ICMP_EQ:
      case llvm::CmpInst::ICMP_SLE:
      case llvm::CmpInst::ICMP_SGE:
      case llvm::CmpInst::ICMP_ULE:
      case llvm::CmpInst::ICMP_UGE:
        return NonZeroFact::NonZero;
      case llvm::CmpInst::ICMP_NE:
      case llvm::CmpInst::ICMP_SLT:
      case llvm::CmpInst::ICMP_SGT:
      case llvm::CmpInst::ICMP_ULT:
      case llvm::CmpInst::ICMP_UGT:
        return NonZeroFact::Zero;
      default:
        return NonZeroFact::Top;
      }
    }
    const NonZeroFact lf = queryFact(state, lhs);
    const NonZeroFact rf = queryFact(state, rhs);
    switch (pred) {
    case llvm::CmpInst::ICMP_EQ:
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
        return NonZeroFact::NonZero;
      if ((lf == NonZeroFact::Zero && rf == NonZeroFact::NonZero) ||
          (lf == NonZeroFact::NonZero && rf == NonZeroFact::Zero))
        return NonZeroFact::Zero;
      return NonZeroFact::Top;
    case llvm::CmpInst::ICMP_NE:
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      if ((lf == NonZeroFact::Zero && rf == NonZeroFact::NonZero) ||
          (lf == NonZeroFact::NonZero && rf == NonZeroFact::Zero))
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    case llvm::CmpInst::ICMP_UGT:
      if (lf == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      if (rf == NonZeroFact::Zero && lf == NonZeroFact::NonZero)
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    case llvm::CmpInst::ICMP_ULT:
      if (rf == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::NonZero)
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    case llvm::CmpInst::ICMP_UGE:
      if (rf == NonZeroFact::Zero)
        return NonZeroFact::NonZero;
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::NonZero)
        return NonZeroFact::Zero;
      return NonZeroFact::Top;
    case llvm::CmpInst::ICMP_ULE:
      if (lf == NonZeroFact::Zero)
        return NonZeroFact::NonZero;
      if (lf == NonZeroFact::NonZero && rf == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      return NonZeroFact::Top;
    case llvm::CmpInst::ICMP_SLE:
    case llvm::CmpInst::ICMP_SGE:
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    case llvm::CmpInst::ICMP_SLT:
    case llvm::CmpInst::ICMP_SGT:
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
        return NonZeroFact::Zero;
      return NonZeroFact::Top;
    default:
      return NonZeroFact::Top;
    }
  }

  return NonZeroFact::Top;
}

NonZeroDomain::State NonZeroDomain::refineFact(State out, const llvm::Value *v, NonZeroFact req) {
  if (out.isBottom() || !v || req == NonZeroFact::Top)
    return out;
  const NonZeroFact cur = queryFact(out, v);
  if (cur != NonZeroFact::Top && cur != req)
    return State(true);
  if (!llvm::isa<llvm::Constant>(v))
    out.set(v, req);
  return out;
}

void NonZeroDomain::refineDereferencedPointer(State &out,
                                              const llvm::Value *ptr,
                                              const llvm::Function &F) {
  if (out.isBottom() || !ptr || F.nullPointerIsDefined())
    return;
  const llvm::Value *cur = ptr;
  for (unsigned depth = 0; depth < 8 && cur; ++depth) {
    if (!cur->getType()->isPointerTy() ||
        cur->getType()->getPointerAddressSpace() != 0)
      break;
    if (!llvm::isa<llvm::Constant>(cur) &&
        queryFact(out, cur) == NonZeroFact::Top) {
      out.set(cur, NonZeroFact::NonZero);
    }
    if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(cur)) {
      if (BC->getSrcTy()->isPointerTy()) {
        cur = BC->getOperand(0);
        continue;
      }
    } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(cur)) {
      if (GEP->hasAllZeroIndices()) {
        cur = GEP->getPointerOperand();
        continue;
      }
    }
    break;
  }
}

NonZeroDomain::State NonZeroDomain::refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  const NonZeroFact lf = queryFact(out, lhs);
  const NonZeroFact rf = queryFact(out, rhs);

  const llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhs == rhs && !isUndefOrPoison(lhs)) {
    switch (pred) {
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
      return State(true);
    default:
      break;
    }
  }

  switch (pred) {
  case llvm::CmpInst::ICMP_EQ:
    if (lf != NonZeroFact::Top && rf != NonZeroFact::Top && lf != rf) {
      // Zero != NonZero; note two NonZero values could still differ, only
      // Zero vs NonZero is a contradiction.
      return State(true);
    }
    if (rf != NonZeroFact::Top)
      out = refineFact(std::move(out), lhs, rf);
    if (lf != NonZeroFact::Top && !out.isBottom())
      out = refineFact(std::move(out), rhs, lf);
    return out;
  case llvm::CmpInst::ICMP_NE:
    if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
      return State(true);
    if (rf == NonZeroFact::Zero)
      return refineFact(std::move(out), lhs, NonZeroFact::NonZero);
    if (lf == NonZeroFact::Zero)
      return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
    return out;
  case llvm::CmpInst::ICMP_SGT:
  case llvm::CmpInst::ICMP_UGT:
    if (rf == NonZeroFact::Zero)
      return refineFact(std::move(out), lhs, NonZeroFact::NonZero);
    if (pred == llvm::CmpInst::ICMP_SGT && lf == NonZeroFact::Zero)
      return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
    if (pred == llvm::CmpInst::ICMP_UGT && lf == NonZeroFact::Zero)
      return State(true); // 0 > unsigned x is impossible
    return out;
  case llvm::CmpInst::ICMP_SLT:
    if (rf == NonZeroFact::Zero || lf == NonZeroFact::Zero) {
      // x < 0 or 0 < y means x != 0 / y != 0
      if (rf == NonZeroFact::Zero)
        out = refineFact(std::move(out), lhs, NonZeroFact::NonZero);
      if (lf == NonZeroFact::Zero && !out.isBottom())
        out = refineFact(std::move(out), rhs, NonZeroFact::NonZero);
    }
    return out;
  case llvm::CmpInst::ICMP_ULT:
    if (rf == NonZeroFact::Zero)
      return State(true); // x <u 0 impossible
    if (lf == NonZeroFact::Zero)
      return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
    return out;
  case llvm::CmpInst::ICMP_ULE:
    if (rf == NonZeroFact::Zero)
      return refineFact(std::move(out), lhs, NonZeroFact::Zero);
    return out;
  case llvm::CmpInst::ICMP_UGE:
    if (lf == NonZeroFact::Zero)
      return refineFact(std::move(out), rhs, NonZeroFact::Zero);
    return out;
  default:
    return out;
  }
}

NonZeroDomain::State NonZeroDomain::refineForCondition(State out, const llvm::Value *cond,
                                  bool truthy, unsigned depth) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : State(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy);
    if (out.isBottom())
      return out;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if (bo->getOpcode() == llvm::Instruction::And && truthy) {
        out = refineForCondition(std::move(out), bo->getOperand(0), true,
                                 depth + 1);
        out = refineForCondition(std::move(out), bo->getOperand(1), true,
                                 depth + 1);
        if (out.isBottom())
          return out;
      } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
        out = refineForCondition(std::move(out), bo->getOperand(0), false,
                                 depth + 1);
        out = refineForCondition(std::move(out), bo->getOperand(1), false,
                                 depth + 1);
        if (out.isBottom())
          return out;
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0))) {
          if (c0->getBitWidth() == 1) {
            out = refineForCondition(std::move(out), bo->getOperand(1),
                                     c0->isOne() ? !truthy : truthy,
                                     depth + 1);
            if (out.isBottom())
              return out;
          }
        } else if (const auto *c1 =
                       llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
          if (c1->getBitWidth() == 1) {
            out = refineForCondition(std::move(out), bo->getOperand(0),
                                     c1->isOne() ? !truthy : truthy,
                                     depth + 1);
            if (out.isBottom())
              return out;
          }
        }
      }
    }
  } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
    if (zext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      out = refineForCondition(std::move(out), zext->getOperand(0), truthy,
                               depth + 1);
      if (out.isBottom())
        return out;
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(cond)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      out = refineForCondition(std::move(out), sext->getOperand(0), truthy,
                               depth + 1);
      if (out.isBottom())
        return out;
    }
  }
  return refineFact(std::move(out), cond,
                    truthy ? NonZeroFact::NonZero : NonZeroFact::Zero);
}

NonZeroDomain::State NonZeroDomain::refineForTakenEdge(const Transition &t, State out) {
  if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
      !t.landsAtBlockEntry())
    return out;
  const llvm::Instruction *term = t.source->getTerminator();
  if (const auto *br = llvm::dyn_cast<llvm::BranchInst>(term)) {
    if (!br->isConditional())
      return out;
    if (br->getSuccessor(0) == br->getSuccessor(1))
      return br->getSuccessor(0) == t.target ? out : State(true);
    if (br->getSuccessor(0) == t.target)
      return refineForCondition(std::move(out), br->getCondition(), true);
    if (br->getSuccessor(1) == t.target)
      return refineForCondition(std::move(out), br->getCondition(), false);
    return State(true);
  }
  if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
    const llvm::Value *cond = sw->getCondition();
    const llvm::BasicBlock *target = t.target;
    if (!target)
      return out;
    if (sw->getDefaultDest() == target) {
      for (const auto &ch : sw->cases()) {
        if (ch.getCaseSuccessor() != target &&
            ch.getCaseValue()->isZero()) {
          return refineFact(std::move(out), cond, NonZeroFact::NonZero);
        }
      }
      return out;
    }
    bool hasCases = false;
    NonZeroFact acc = NonZeroFact::Top;
    for (const auto &ch : sw->cases()) {
      if (ch.getCaseSuccessor() != target)
        continue;
      NonZeroFact cf =
          ch.getCaseValue()->isZero() ? NonZeroFact::Zero : NonZeroFact::NonZero;
      if (!hasCases) {
        acc = cf;
        hasCases = true;
      } else {
        acc = joinFacts(acc, cf);
      }
    }
    if (hasCases && acc != NonZeroFact::Top)
      return refineFact(std::move(out), cond, acc);
  }
  return out;
}

NonZeroDomain::State NonZeroDomain::applyIncomingPhis(const Transition &t, State out) {
  if (out.isBottom() || !t.source)
    return out;
  if (!t.target) {
    if (t.stopBefore == nullptr && t.targetOrdinal == 0 &&
        t.source->getParent() && !t.source->getParent()->empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          out.set(&t.source->getParent()->getEntryBlock(),
                  queryFact(out, ret->getReturnValue()));
        }
      }
    }
    return out;
  }
  if (!t.landsAtBlockEntry())
    return out;
  llvm::SmallVector<std::pair<const llvm::PHINode *, NonZeroFact>, 8> updates;
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    const int idx =
        phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
    const llvm::Value *inc =
        idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                 : nullptr;
    updates.emplace_back(phi, queryFact(out, inc));
  }
  for (const auto &u : updates)
    out.set(u.first, u.second);
  return out;
}

NonZeroFact NonZeroDomain::returnedFact(const llvm::Function &callee,
                                  const State &calleeSummary) {
  if (!callee.empty()) {
    const NonZeroFact slot = calleeSummary.get(&callee.getEntryBlock());
    if (slot != NonZeroFact::Top)
      return slot;
  }
  NonZeroFact result = NonZeroFact::Top;
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const NonZeroFact f = queryFact(calleeSummary, ret->getReturnValue());
    result = sawReturn ? joinFacts(result, f) : f;
    sawReturn = true;
    if (result == NonZeroFact::Top)
      break;
  }
  return sawReturn ? result : NonZeroFact::Top;
}

const HeapRegionOracle * NonZeroDomain::resolveOracle(const llvm::Module *M) const {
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

} // namespace plasma
} // namespace lotus
