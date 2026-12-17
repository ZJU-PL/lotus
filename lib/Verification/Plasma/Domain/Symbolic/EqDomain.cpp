//===-- Verification/Plasma/Domain/Symbolic/EqDomain.cpp --------------------------===//
//
// Out-of-line implementations for EqDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"
#include "Verification/Plasma/Memory/SingletonScalars.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"

#include "llvm/ADT/SmallPtrSet.h"

namespace lotus {
namespace plasma {

namespace {

bool isUndefOrPoison(const llvm::Value *v) {
  return !v || llvm::isa<llvm::UndefValue>(v) ||
         llvm::isa<llvm::PoisonValue>(v);
}

} // namespace

void EqState::setBottom(bool b) {
  isBottom_ = b;
  if (b) {
    parent_.clear();
    integerConstants_.clear();
    memory_.clear();
    regionMemory_.clear();
    disequalities_.clear();
    terms_.clear();
    memVersion_ = 0;
    hasNullPointer_ = false;
  }
}

bool EqState::isCommutativeOpcode(unsigned kind) {
  switch (kind) {
  case llvm::Instruction::Add:
  case llvm::Instruction::Mul:
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
    return true;
  default:
    return false;
  }
}

HerbrandTerm EqState::canonicalizeTerm(HerbrandTerm term) const {
  for (const llvm::Value *&arg : term.args)
    arg = find(arg);
  if (isCommutativeOpcode(term.kind) && term.args.size() == 2) {
    if (std::less<const llvm::Value *>()(term.args[1], term.args[0]))
      std::swap(term.args[0], term.args[1]);
  }
  return term;
}

bool EqState::hasDistinctKnownConstants(const llvm::Value *ra,
                                        const llvm::Value *rb) const {
  if (!ra || !rb || ra == rb)
    return false;
  const auto *ca = llvm::dyn_cast<llvm::ConstantInt>(ra);
  const auto *cb = llvm::dyn_cast<llvm::ConstantInt>(rb);
  if (ca && cb && ca->getBitWidth() == cb->getBitWidth() &&
      ca->getValue() != cb->getValue())
    return true;
  const auto &icRead = integerConstants_.read();
  auto ita = icRead.find(ra);
  auto itb = icRead.find(rb);
  if (ita != icRead.end() && itb != icRead.end()) {
    for (const auto &kv : ita->second) {
      auto ob = itb->second.find(kv.first);
      if (ob != itb->second.end() &&
          kv.second->getValue() != ob->second->getValue())
        return true;
    }
  }
  if (ca && itb != icRead.end()) {
    auto ob = itb->second.find(ca->getBitWidth());
    if (ob != itb->second.end() && ca->getValue() != ob->second->getValue())
      return true;
  }
  if (cb && ita != icRead.end()) {
    auto oa = ita->second.find(cb->getBitWidth());
    if (oa != ita->second.end() && cb->getValue() != oa->second->getValue())
      return true;
  }
  return false;
}

bool EqState::impliesTerm(const HerbrandTerm &term,
                          const llvm::Value *rep) const {
  if (isBottom_)
    return true;
  if (!rep || terms_.empty())
    return false;
  HerbrandTerm canon = canonicalizeTerm(term);
  const auto &tMap = terms_.read();
  auto it = tMap.find(canon);
  if (it == tMap.end())
    return false;
  return find(it->second) == find(rep);
}

void EqState::clearArrayTerms() {
  const auto &tRead = terms_.read();
  if (tRead.empty())
    return;
  bool anyArray = false;
  for (const auto &kv : tRead) {
    if (kv.first.isArraySelect()) {
      anyArray = true;
      break;
    }
  }
  if (!anyArray)
    return;
  auto &tMap = terms_.write();
  for (auto it = tMap.begin(); it != tMap.end();) {
    if (it->first.isArraySelect())
      it = tMap.erase(it);
    else
      ++it;
  }
  if (tMap.empty())
    terms_.clear();
}

void EqState::addDisequality(const llvm::Value *a, const llvm::Value *b) {
  if (isBottom_ || !a || !b || isUndefOrPoison(a) || isUndefOrPoison(b))
    return;
  const llvm::Value *ra = find(a);
  const llvm::Value *rb = find(b);
  if (ra == rb) {
    setBottom(true);
    return;
  }
  if (areDefinitelyNotEqual(ra, rb))
    return;
  ensure(ra);
  ensure(rb);
  disequalities_.write().insert(makeCanonicalPair(ra, rb));
}

bool EqState::areDefinitelyNotEqual(const llvm::Value *a,
                                    const llvm::Value *b) const {
  if (isBottom_)
    return true;
  if (!a || !b)
    return false;
  const llvm::Value *ra = find(a);
  const llvm::Value *rb = find(b);
  if (ra == rb)
    return false;
  if (!disequalities_.empty() &&
      disequalities_.read().count(makeCanonicalPair(ra, rb)) != 0)
    return true;
  return hasDistinctKnownConstants(ra, rb);
}

void EqState::registerTerm(HerbrandTerm term, const llvm::Value *v) {
  if (isBottom_ || !v || isUndefOrPoison(v))
    return;
  for (const llvm::Value *arg : term.args) {
    if (!arg || isUndefOrPoison(arg))
      return;
  }
  HerbrandTerm canon = canonicalizeTerm(std::move(term));
  {
    const auto &tRead = terms_.read();
    auto it = tRead.find(canon);
    if (it != tRead.end()) {
      const llvm::Value *existing = it->second;
      unite(v, existing);
      return;
    }
    if (tRead.size() >= kMaxHerbrandTerms) {
      bool anyEvict = false;
      for (const auto &kv : tRead) {
        if (kv.first.isArraySelect() && kv.first.memVersion < memVersion_) {
          anyEvict = true;
          break;
        }
      }
      if (!anyEvict)
        return;
      auto &tMap = terms_.write();
      for (auto tit = tMap.begin();
           tit != tMap.end() && tMap.size() >= kMaxHerbrandTerms;) {
        if (tit->first.isArraySelect() && tit->first.memVersion < memVersion_)
          tit = tMap.erase(tit);
        else
          ++tit;
      }
      if (tMap.size() >= kMaxHerbrandTerms)
        return;
      tMap.emplace(std::move(canon), find(v));
      return;
    }
  }
  terms_.write().emplace(std::move(canon), find(v));
}

const llvm::Value * EqState::find(const llvm::Value *v) const {
  if (!v)
    return v;
  const llvm::Value *root = v;
  auto it = parent_.find(root);
  while (it != parent_.end() && it->second != root) {
    root = it->second;
    it = parent_.find(root);
  }
  // Iterative compression also handles long chains without recursive stack
  // growth when many equalities are conjoined.
  while (v != root) {
    auto current = parent_.find(v);
    const llvm::Value *next = current->second;
    current->second = root;
    v = next;
  }
  return root;
}

void EqState::unite(const llvm::Value *a, const llvm::Value *b) {
  if (isBottom_ || !a || !b)
    return;
  std::vector<std::pair<const llvm::Value *, const llvm::Value *>> worklist;
  worklist.emplace_back(a, b);
  constexpr std::size_t kMaxClosureSteps = 512;
  std::size_t steps = 0;

  while (!worklist.empty() && !isBottom_ && steps < kMaxClosureSteps) {
    const auto pair = worklist.back();
    worklist.pop_back();
    ++steps;

    const llvm::Value *ra = find(pair.first);
    const llvm::Value *rb = find(pair.second);
    if (ra == rb)
      continue;

    if (!disequalities_.empty() &&
        disequalities_.read().count(makeCanonicalPair(ra, rb)) != 0) {
      setBottom(true);
      return;
    }

    ensure(ra);
    ensure(rb);
    if (!integerConstants_.empty()) {
      const auto &icRead = integerConstants_.read();
      auto ca = icRead.find(ra);
      auto cb = icRead.find(rb);
      if (ca != icRead.end() && cb != icRead.end()) {
        for (const auto &constant : ca->second) {
          auto other = cb->second.find(constant.first);
          if (other != cb->second.end() &&
              constant.second->getValue() != other->second->getValue()) {
            setBottom(true);
            return;
          }
        }
      }
      if (ca != icRead.end()) {
        auto &icWrite = integerConstants_.write();
        auto caW = icWrite.find(ra);
        auto constants = std::move(caW->second);
        icWrite.erase(caW);
        auto &target = icWrite[rb];
        target.insert(constants.begin(), constants.end());
      }
    }
    parent_[ra] = rb;

    if (!disequalities_.empty()) {
      bool anyDiseqUsesRa = false;
      for (const auto &dq : disequalities_.read()) {
        if (dq.first == ra || dq.second == ra) {
          anyDiseqUsesRa = true;
          break;
        }
      }
      if (anyDiseqUsesRa) {
        DisequalitySet updated;
        for (const auto &dq : disequalities_.read()) {
          const llvm::Value *d1 = (dq.first == ra) ? rb : find(dq.first);
          const llvm::Value *d2 = (dq.second == ra) ? rb : find(dq.second);
          if (d1 == d2) {
            setBottom(true);
            return;
          }
          updated.insert(makeCanonicalPair(d1, d2));
        }
        disequalities_.replaceWith(std::move(updated));
      }
    }

    if (!terms_.empty()) {
      bool anyTermUsesRa = false;
      for (const auto &kv : terms_.read()) {
        if (kv.second == ra) {
          anyTermUsesRa = true;
          break;
        }
        for (const llvm::Value *arg : kv.first.args) {
          if (arg == ra) {
            anyTermUsesRa = true;
            break;
          }
        }
        if (anyTermUsesRa)
          break;
      }
      if (anyTermUsesRa) {
        TermMap updatedTerms;
        for (const auto &kv : terms_.read()) {
          HerbrandTerm canon = canonicalizeTerm(kv.first);
          const llvm::Value *rep = find(kv.second);
          auto ins = updatedTerms.emplace(std::move(canon), rep);
          if (!ins.second && ins.first->second != rep) {
            worklist.emplace_back(ins.first->second, rep);
          }
        }
        terms_.replaceWith(std::move(updatedTerms));
      }
    }
  }
}

void EqState::ensure(const llvm::Value *v) {
  if (!isBottom_ && v && parent_.find(v) == parent_.end()) {
    parent_[v] = v;
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(v))
      integerConstants_.write()[v][constant->getBitWidth()] = constant;
    else if (llvm::isa<llvm::ConstantPointerNull>(v))
      hasNullPointer_ = true;
  }
}

const llvm::ConstantInt * EqState::knownInteger(const llvm::Value *v) const {
  if (isBottom_ || !v || !v->getType()->isIntegerTy())
    return nullptr;
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(v))
    return constant;
  if (integerConstants_.empty())
    return nullptr;
  const auto &ic = integerConstants_.read();
  auto it = ic.find(find(v));
  if (it == ic.end())
    return nullptr;
  auto constant = it->second.find(v->getType()->getIntegerBitWidth());
  return constant == it->second.end() ? nullptr : constant->second;
}

void EqState::isolate(const llvm::Value *v) {
  if (isBottom_ || !v)
    return;
  auto remapOrDropAux = [&](const llvm::Value *replacement) {
    if (!disequalities_.empty()) {
      bool anyDiseqMentionsV = false;
      for (const auto &dq : disequalities_.read()) {
        if (dq.first == v || dq.second == v) {
          anyDiseqMentionsV = true;
          break;
        }
      }
      if (anyDiseqMentionsV) {
        DisequalitySet updated;
        for (const auto &dq : disequalities_.read()) {
          const llvm::Value *d1 = (dq.first == v) ? replacement : dq.first;
          const llvm::Value *d2 = (dq.second == v) ? replacement : dq.second;
          if (!d1 || !d2 || d1 == d2)
            continue;
          updated.insert(makeCanonicalPair(d1, d2));
        }
        disequalities_.replaceWith(std::move(updated));
      }
    }
    if (!terms_.empty()) {
      bool anyTermMentionsV = false;
      for (const auto &kv : terms_.read()) {
        if (kv.second == v) {
          anyTermMentionsV = true;
          break;
        }
        for (const llvm::Value *arg : kv.first.args) {
          if (arg == v) {
            anyTermMentionsV = true;
            break;
          }
        }
        if (anyTermMentionsV)
          break;
      }
      if (anyTermMentionsV) {
        TermMap updatedTerms;
        for (const auto &kv : terms_.read()) {
          const llvm::Value *rep = (kv.second == v) ? replacement : kv.second;
          if (!rep)
            continue;
          HerbrandTerm t = kv.first;
          bool ok = true;
          for (const llvm::Value *&arg : t.args) {
            if (arg == v) {
              if (!replacement) {
                ok = false;
                break;
              }
              arg = replacement;
            }
          }
          if (!ok)
            continue;
          if (isCommutativeOpcode(t.kind) && t.args.size() == 2) {
            if (std::less<const llvm::Value *>()(t.args[1], t.args[0]))
              std::swap(t.args[0], t.args[1]);
          }
          updatedTerms.emplace(std::move(t), rep);
        }
        terms_.replaceWith(std::move(updatedTerms));
      }
    }
  };
  auto eraseFromMemoryVal = [&](const llvm::Value *target) {
    if (!memory_.empty()) {
      bool any = false;
      for (const auto &kv : memory_.read()) {
        if (kv.second == target) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &mw = memory_.write();
        for (auto it = mw.begin(); it != mw.end();) {
          auto cur = it++;
          if (cur->second == target)
            mw.erase(cur);
        }
        if (mw.empty())
          memory_.clear();
      }
    }
    if (!regionMemory_.empty()) {
      bool any = false;
      for (const auto &kv : regionMemory_.read()) {
        if (kv.second == target) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &rmw = regionMemory_.write();
        for (auto it = rmw.begin(); it != rmw.end();) {
          if (it->second == target)
            it = rmw.erase(it);
          else
            ++it;
        }
        if (rmw.empty())
          regionMemory_.clear();
      }
    }
  };
  auto replaceInMemoryVal = [&](const llvm::Value *oldVal,
                                const llvm::Value *newVal) {
    if (!memory_.empty()) {
      bool any = false;
      for (const auto &kv : memory_.read()) {
        if (kv.second == oldVal) {
          any = true;
          break;
        }
      }
      if (any) {
        for (auto &kv : memory_.write()) {
          if (kv.second == oldVal)
            kv.second = newVal;
        }
      }
    }
    if (!regionMemory_.empty()) {
      bool any = false;
      for (const auto &kv : regionMemory_.read()) {
        if (kv.second == oldVal) {
          any = true;
          break;
        }
      }
      if (any) {
        for (auto &kv : regionMemory_.write()) {
          if (kv.second == oldVal)
            kv.second = newVal;
        }
      }
    }
  };
  auto itV = parent_.find(v);
  if (itV == parent_.end()) {
    eraseFromMemoryVal(v);
    remapOrDropAux(nullptr);
    return;
  }
  const llvm::Value *oldRoot = find(v);
  for (auto &kv : parent_) {
    find(kv.first);
  }
  const llvm::Value *newRoot = nullptr;
  for (const auto &kv : parent_) {
    if (kv.first != v && kv.second == oldRoot) {
      newRoot = kv.first;
      break;
    }
  }
  if (oldRoot == v) {
    if (newRoot) {
      parent_[newRoot] = newRoot;
      for (auto &kv : parent_) {
        if (kv.first != v && kv.second == v)
          kv.second = newRoot;
      }
      replaceInMemoryVal(v, newRoot);
      remapOrDropAux(newRoot);
    } else {
      eraseFromMemoryVal(v);
      remapOrDropAux(nullptr);
    }
  } else if (newRoot) {
    replaceInMemoryVal(v, oldRoot);
    remapOrDropAux(oldRoot);
  }
  parent_.erase(v);
  if (!integerConstants_.empty())
    rebuildIntegerConstants();
}

std::unordered_set<const llvm::Value *> EqState::keys() const {
  std::unordered_set<const llvm::Value *> k;
  for (const auto &p : parent_)
    k.insert(p.first);
  for (const auto &p : memory_.read())
    k.insert(p.second);
  for (const auto &p : regionMemory_.read())
    k.insert(p.second);
  for (const auto &dq : disequalities_.read()) {
    k.insert(dq.first);
    k.insert(dq.second);
  }
  return k;
}

void EqState::rename(const std::map<const llvm::Value *, const llvm::Value *> &names) {
  std::unordered_set<const llvm::Value *> targets;
  for (const auto &entry : names) {
    requireVariable(entry.first);
    requireVariable(entry.second);
    if (entry.first->getType() != entry.second->getType() ||
        !targets.insert(entry.second).second)
      throw std::invalid_argument(
          "Equality renaming must be injective and preserve types");
  }
  *this = transformNames([&](const llvm::Value *v) {
    auto it = names.find(v);
    return it != names.end() ? it->second : (targets.count(v) ? nullptr : v);
  });
}

void EqState::assignCopy(const llvm::Value *destination, const llvm::Value *source) {
  requireVariable(destination);
  if (!source || destination->getType() != source->getType())
    throw std::invalid_argument("Equality copy must preserve types");
  if (isBottom_ || destination == source)
    return;
  isolate(destination);
  if (!llvm::isa<llvm::UndefValue>(source) &&
      !llvm::isa<llvm::PoisonValue>(source))
    unite(destination, source);
}

const llvm::Value * EqState::getMemory(const llvm::Value *region) const {
  if (isBottom_ || memory_.empty())
    return nullptr;
  const auto &m = memory_.read();
  auto it = m.find(region);
  if (it == m.end())
    return nullptr;
  return find(it->second);
}

void EqState::setMemory(const llvm::Value *region, const llvm::Value *rep) {
  if (isBottom_)
    return;
  if (rep) {
    const llvm::Value *r = find(rep);
    const auto &mRead = memory_.read();
    auto it = mRead.find(region);
    if (it != mRead.end() && it->second == r)
      return;
    memory_.write()[region] = r;
  } else {
    const auto &mRead = memory_.read();
    if (mRead.find(region) == mRead.end())
      return;
    if (mRead.size() == 1) {
      memory_.clear();
      return;
    }
    memory_.write().erase(region);
  }
}

const llvm::Value * EqState::getRegionMemory(const RegionKey &k) const {
  if (isBottom_ || !k.isValid() || regionMemory_.empty())
    return nullptr;
  const auto &rm = regionMemory_.read();
  auto it = rm.find(k);
  if (it == rm.end())
    return nullptr;
  return find(it->second);
}

void EqState::setRegionMemory(const RegionKey &k, const llvm::Value *rep) {
  if (isBottom_ || !k.isValid())
    return;
  if (!regionMemory_.empty()) {
    bool anyOverlap = false;
    for (const auto &kv : regionMemory_.read()) {
      if (k.overlaps(kv.first)) {
        anyOverlap = true;
        break;
      }
    }
    if (anyOverlap) {
      auto &rm = regionMemory_.write();
      for (auto it = rm.begin(); it != rm.end();) {
        if (k.overlaps(it->first))
          it = rm.erase(it);
        else
          ++it;
      }
      if (rm.empty() && !rep) {
        regionMemory_.clear();
        return;
      }
    }
  }
  if (rep)
    regionMemory_.write()[k] = find(rep);
}

void EqState::constrainRegionMemory(const RegionKey &k, const llvm::Value *rep) {
  if (isBottom_ || !k.isValid() || !rep)
    return;
  ensure(rep);
  if (const llvm::Value *previous = getRegionMemory(k))
    unite(previous, rep);
  if (!isBottom_)
    regionMemory_.write()[k] = find(rep);
}

void EqState::havocRegionKey(const RegionKey &k) {
  if (!k.isValid() || regionMemory_.empty())
    return;
  bool any = false;
  for (const auto &kv : regionMemory_.read()) {
    if (k.overlaps(kv.first)) {
      any = true;
      break;
    }
  }
  if (!any)
    return;
  auto &rm = regionMemory_.write();
  for (auto it = rm.begin(); it != rm.end();) {
    if (k.overlaps(it->first))
      it = rm.erase(it);
    else
      ++it;
  }
  if (rm.empty())
    regionMemory_.clear();
}

void EqState::havocRegionId(uint32_t rid) {
  if (regionMemory_.empty())
    return;
  bool any = false;
  for (const auto &kv : regionMemory_.read()) {
    if (kv.first.regionId == rid) {
      any = true;
      break;
    }
  }
  if (!any)
    return;
  auto &rm = regionMemory_.write();
  for (auto it = rm.begin(); it != rm.end();) {
    if (it->first.regionId == rid)
      it = rm.erase(it);
    else
      ++it;
  }
  if (rm.empty())
    regionMemory_.clear();
}

EqState EqState::join(const EqState &other) const {
  if (this == &other)
    return *this;
  if (isBottom_)
    return other;
  if (other.isBottom_)
    return *this;
  EqState out;
  llvm::DenseMap<std::pair<const llvm::Value *, const llvm::Value *>,
                 const llvm::Value *>
      repByPair;
  if (!parent_.empty() || !other.parent_.empty()) {
    repByPair.reserve(parent_.size() + other.parent_.size());
    auto processKey = [&](const llvm::Value *v) {
      if (!v)
        return;
      const auto key = std::make_pair(find(v), other.find(v));
      auto [it, inserted] = repByPair.try_emplace(key, v);
      if (!inserted) {
        out.ensure(it->second);
        out.ensure(v);
        out.unite(v, it->second);
      }
    };
    for (const auto &kv : parent_)
      processKey(kv.first);
    for (const auto &kv : other.parent_) {
      if (parent_.find(kv.first) == parent_.end())
        processKey(kv.first);
    }
  }
  if (!memory_.empty() && !other.memory_.empty()) {
    const auto &om = other.memory_.read();
    for (const auto &kv : memory_.read()) {
      auto itO = om.find(kv.first);
      if (itO == om.end())
        continue;
      const auto key = std::make_pair(find(kv.second), other.find(itO->second));
      auto repIt = repByPair.find(key);
      if (repIt != repByPair.end()) {
        out.setMemory(kv.first, repIt->second);
      } else if (key.first == key.second && key.first) {
        out.setMemory(kv.first, key.first);
      }
    }
  }
  if (!regionMemory_.empty() && !other.regionMemory_.empty()) {
    const auto &orm = other.regionMemory_.read();
    for (const auto &kv : regionMemory_.read()) {
      auto itO = orm.find(kv.first);
      if (itO == orm.end())
        continue;
      const auto key = std::make_pair(find(kv.second), other.find(itO->second));
      auto repIt = repByPair.find(key);
      if (repIt != repByPair.end()) {
        out.regionMemory_.write()[kv.first] = out.find(repIt->second);
      } else if (key.first == key.second && key.first) {
        out.regionMemory_.write()[kv.first] = out.find(key.first);
      }
    }
  }

  // Preserve disequalities implied by both states.
  if (!disequalities_.empty() || !other.disequalities_.empty() ||
      (!integerConstants_.empty() && !other.integerConstants_.empty())) {
    llvm::SmallPtrSet<const llvm::Value *, 32> activeA;
    for (const auto &dq : disequalities_.read()) {
      activeA.insert(find(dq.first));
      activeA.insert(find(dq.second));
    }
    for (const auto &kv : integerConstants_.read())
      activeA.insert(find(kv.first));
    llvm::SmallPtrSet<const llvm::Value *, 32> activeB;
    for (const auto &dq : other.disequalities_.read()) {
      activeB.insert(other.find(dq.first));
      activeB.insert(other.find(dq.second));
    }
    for (const auto &kv : other.integerConstants_.read())
      activeB.insert(other.find(kv.first));

    llvm::SmallVector<const llvm::Value *, 32> activeReps;
    if (!activeA.empty() && !activeB.empty()) {
      for (const auto &entry : repByPair) {
        const bool inA = activeA.count(entry.first.first) != 0 ||
                         llvm::isa<llvm::ConstantInt>(entry.first.first);
        const bool inB = activeB.count(entry.first.second) != 0 ||
                         llvm::isa<llvm::ConstantInt>(entry.first.second);
        if (inA && inB)
          activeReps.push_back(entry.second);
      }
    }
    if (activeReps.size() <= 128) {
      for (std::size_t i = 0; i < activeReps.size(); ++i) {
        for (std::size_t j = i + 1; j < activeReps.size(); ++j) {
          const llvm::Value *r1 = activeReps[i];
          const llvm::Value *r2 = activeReps[j];
          if (areDefinitelyNotEqual(r1, r2) &&
              other.areDefinitelyNotEqual(r1, r2) &&
              !out.areDefinitelyNotEqual(r1, r2)) {
            out.addDisequality(r1, r2);
          }
        }
      }
    }
    for (const auto &dq : disequalities_.read()) {
      if (other.areDefinitelyNotEqual(dq.first, dq.second) &&
          !out.areDefinitelyNotEqual(dq.first, dq.second)) {
        out.addDisequality(dq.first, dq.second);
      }
    }
    for (const auto &dq : other.disequalities_.read()) {
      if (areDefinitelyNotEqual(dq.first, dq.second) &&
          !out.areDefinitelyNotEqual(dq.first, dq.second)) {
        out.addDisequality(dq.first, dq.second);
      }
    }
  }

  // Preserve common Herbrand terms via anti-unification over repByPair.
  // terms_ and other.terms_ are ordered by (kind, bitWidth, memVersion,
  // extraTag, args.size()), so matching signature buckets align via a two-pointer
  // merge with zero intermediate map allocations.
  out.memVersion_ = std::max(memVersion_, other.memVersion_);
  const bool allowArraySelect = (memVersion_ == other.memVersion_);
  if (!terms_.empty() && !other.terms_.empty()) {
    const auto &tA = terms_.read();
    const auto &tB = other.terms_.read();
    using RepPairList =
        llvm::SmallVector<std::pair<const llvm::Value *, const llvm::Value *>,
                          2>;
    llvm::DenseMap<const llvm::Value *, RepPairList> pairsByA;
    pairsByA.reserve(repByPair.size());
    for (const auto &entry : repByPair)
      pairsByA[entry.first.first].emplace_back(entry.first.second, entry.second);

    auto compareTermSig = [](const HerbrandTerm &a,
                             const HerbrandTerm &b) -> int {
      if (a.kind != b.kind)
        return a.kind < b.kind ? -1 : 1;
      if (a.bitWidth != b.bitWidth)
        return a.bitWidth < b.bitWidth ? -1 : 1;
      if (a.memVersion != b.memVersion)
        return a.memVersion < b.memVersion ? -1 : 1;
      if (a.extraTag != b.extraTag)
        return a.extraTag < b.extraTag ? -1 : 1;
      if (a.args.size() != b.args.size())
        return a.args.size() < b.args.size() ? -1 : 1;
      return 0;
    };
    auto resolveJoinRep = [&](const llvm::Value *ra,
                              const llvm::Value *rb) -> const llvm::Value * {
      auto it = repByPair.find(std::make_pair(ra, rb));
      if (it != repByPair.end())
        return it->second;
      if (ra && ra == rb)
        return ra;
      return nullptr;
    };
    auto itA = tA.begin();
    auto itB = tB.begin();
    while (itA != tA.end() && itB != tB.end()) {
      const int cmp = compareTermSig(itA->first, itB->first);
      if (cmp < 0) {
        ++itA;
        continue;
      }
      if (cmp > 0) {
        ++itB;
        continue;
      }
      auto endA = std::next(itA);
      while (endA != tA.end() && compareTermSig(itA->first, endA->first) == 0)
        ++endA;
      auto endB = std::next(itB);
      while (endB != tB.end() && compareTermSig(itB->first, endB->first) == 0)
        ++endB;
      if (!(itA->first.isArraySelect() && !allowArraySelect)) {
        using BIter = decltype(itB);
        struct BEntry {
          BIter it;
          llvm::SmallVector<const llvm::Value *, 2> argRoots;
        };
        llvm::SmallVector<BEntry, 8> bBucket;
        llvm::DenseMap<const llvm::Value *, llvm::SmallVector<std::size_t, 4>>
            bByRep;
        for (auto bCur = itB; bCur != endB; ++bCur) {
          const llvm::Value *rb = other.find(bCur->second);
          if (!rb)
            continue;
          const std::size_t idx = bBucket.size();
          BEntry entry;
          entry.it = bCur;
          entry.argRoots.reserve(bCur->first.args.size());
          for (const llvm::Value *arg : bCur->first.args)
            entry.argRoots.push_back(other.find(arg));
          bBucket.push_back(std::move(entry));
          bByRep[rb].push_back(idx);
        }
        if (!bBucket.empty()) {
          llvm::SmallVector<const llvm::Value *, 2> aArgRoots;
          for (auto aCur = itA; aCur != endA; ++aCur) {
            const llvm::Value *ra = find(aCur->second);
            if (!ra)
              continue;
            aArgRoots.clear();
            for (const llvm::Value *arg : aCur->first.args)
              aArgRoots.push_back(find(arg));
            auto matchBucket = [&](const llvm::Value *rb,
                                   const llvm::Value *outRep) {
              auto bIt = bByRep.find(rb);
              if (bIt == bByRep.end())
                return;
              for (std::size_t bIdx : bIt->second) {
                const BEntry &bEntry = bBucket[bIdx];
                auto tryMatch = [&](bool swapped) -> bool {
                  HerbrandTerm joined = aCur->first;
                  for (std::size_t i = 0; i < aArgRoots.size(); ++i) {
                    const std::size_t j = swapped ? (1 - i) : i;
                    const llvm::Value *outArg =
                        resolveJoinRep(aArgRoots[i], bEntry.argRoots[j]);
                    if (!outArg)
                      return false;
                    joined.args[i] = outArg;
                  }
                  out.registerTerm(std::move(joined), outRep);
                  return true;
                };
                if (!tryMatch(false) && isCommutativeOpcode(aCur->first.kind) &&
                    aArgRoots.size() == 2) {
                  tryMatch(true);
                }
              }
            };
            bool sawSelf = false;
            auto pIt = pairsByA.find(ra);
            if (pIt != pairsByA.end()) {
              for (const auto &pr : pIt->second) {
                if (pr.first == ra)
                  sawSelf = true;
                matchBucket(pr.first, pr.second);
              }
            }
            if (!sawSelf)
              matchBucket(ra, ra);
          }
        }
      }
      itA = endA;
      itB = endB;
    }
    for (const auto &kv : tA) {
      if (kv.first.isArraySelect() && !allowArraySelect)
        continue;
      if (other.impliesTerm(kv.first, kv.second))
        out.registerTerm(kv.first, kv.second);
    }
    for (const auto &kv : tB) {
      if (kv.first.isArraySelect() && !allowArraySelect)
        continue;
      if (impliesTerm(kv.first, kv.second))
        out.registerTerm(kv.first, kv.second);
    }
  }
  return out;
}

EqState EqState::meet(const EqState &other) const {
  if (isBottom_ || other.isBottom_)
    return EqState(true);
  EqState out = *this;
  for (const auto &kv : other.parent_) {
    out.unite(kv.first, other.find(kv.first));
    if (out.isBottom_)
      return out;
  }
  for (const auto &kv : other.memory_.read()) {
    if (const llvm::Value *previous = out.getMemory(kv.first))
      out.unite(previous, kv.second);
    if (out.isBottom_)
      return out;
    out.memory_.write()[kv.first] = out.find(kv.second);
  }
  for (const auto &kv : other.regionMemory_.read()) {
    if (const llvm::Value *previous = out.getRegionMemory(kv.first))
      out.unite(previous, kv.second);
    if (out.isBottom_)
      return out;
    out.regionMemory_.write()[kv.first] = out.find(kv.second);
  }
  for (const auto &dq : other.disequalities_.read()) {
    out.addDisequality(dq.first, dq.second);
    if (out.isBottom_)
      return out;
  }
  out.memVersion_ = std::max(out.memVersion_, other.memVersion_);
  for (const auto &kv : other.terms_.read()) {
    out.registerTerm(kv.first, kv.second);
    if (out.isBottom_)
      return out;
  }
  return out;
}

bool EqState::isContainedIn(const EqState &b) const {
  if (isBottom_)
    return true;
  if (b.isBottom_)
    return false;
  if (this == &b)
    return true;
  for (const auto &kv : b.parent_) {
    const llvm::Value *v = kv.first;
    const llvm::Value *rb = b.find(v);
    if (rb != v && find(v) != find(rb))
      return false;
  }
  if (!memory_.sameBacking(b.memory_)) {
    for (const auto &kv : b.memory_.read()) {
      const llvm::Value *ma = getMemory(kv.first);
      if (!ma)
        return false;
      const llvm::Value *mb = b.find(kv.second);
      if (find(ma) != find(mb))
        return false;
    }
  }
  if (!regionMemory_.sameBacking(b.regionMemory_)) {
    for (const auto &kv : b.regionMemory_.read()) {
      const llvm::Value *ma = getRegionMemory(kv.first);
      if (!ma)
        return false;
      const llvm::Value *mb = b.find(kv.second);
      if (find(ma) != find(mb))
        return false;
    }
  }
  if (!disequalities_.sameBacking(b.disequalities_)) {
    for (const auto &dq : b.disequalities_.read()) {
      if (!areDefinitelyNotEqual(dq.first, dq.second))
        return false;
    }
  }
  if (!terms_.sameBacking(b.terms_)) {
    for (const auto &kv : b.terms_.read()) {
      if (!impliesTerm(kv.first, kv.second))
        return false;
    }
  }
  return true;
}

bool EqState::operator==(const EqState &o) const {
  if (isBottom_ || o.isBottom_)
    return isBottom_ == o.isBottom_;
  return isContainedIn(o) && o.isContainedIn(*this);
}

void EqState::rebuildIntegerConstants() {
  integerConstants_.clear();
  for (const auto &entry : parent_)
    if (const auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(entry.first))
      integerConstants_.write()[find(constant)][constant->getBitWidth()] =
          constant;
}

std::vector<const llvm::Value *> EqDomain::trackedVariables(const EqState &s) {
  std::vector<const llvm::Value *> variables;
  for (const llvm::Value *v : s.keys())
    if (!llvm::isa<llvm::Constant>(v))
      variables.push_back(v);
  return variables;
}

EqState EqDomain::forget(EqState s, const llvm::Value *v) const {
  if (!v || llvm::isa<llvm::Constant>(v))
    throw std::invalid_argument("Expected an equality variable");
  s.isolate(v);
  return s;
}

EqState EqDomain::forget(EqState s,
                         const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom() || vars.empty())
    return s;
  for (const llvm::Value *v : vars) {
    if (v && !llvm::isa<llvm::Constant>(v))
      s.isolate(v);
  }
  return s;
}

EqState EqDomain::rename(
      EqState s,
      const std::map<const llvm::Value *, const llvm::Value *> &renaming) const {
  s.rename(renaming);
  return s;
}

EqState EqDomain::expand(EqState s, const llvm::Value *var,
                         const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s.isolate(newVar);

  const llvm::Value *varRoot = s.find(var);
  if (const auto *ci = s.knownInteger(var)) {
    if (ci->getType() == newVar->getType())
      s.unite(newVar, ci);
  } else if (llvm::isa<llvm::ConstantPointerNull>(varRoot)) {
    if (varRoot->getType() == newVar->getType())
      s.unite(newVar, varRoot);
  }

  if (!s.isBottom() && !s.disequalities().empty()) {
    std::vector<const llvm::Value *> nePartners;
    for (const auto &dq : s.disequalities()) {
      const llvm::Value *r1 = s.find(dq.first);
      const llvm::Value *r2 = s.find(dq.second);
      if (r1 == varRoot && r2 && r2 != varRoot)
        nePartners.push_back(r2);
      else if (r2 == varRoot && r1 && r1 != varRoot)
        nePartners.push_back(r1);
    }
    for (const llvm::Value *partner : nePartners)
      s.addDisequality(newVar, partner);
  }
  return s;
}

EqState EqDomain::minimize(EqState s) const {
  if (s.isBottom())
    return s;
  std::map<const llvm::Value *, unsigned> rootCount;
  for (const llvm::Value *v : s.keys()) {
    if (v)
      ++rootCount[s.find(v)];
  }
  std::set<const llvm::Value *> active;
  for (const llvm::Value *v : s.keys()) {
    if (!v)
      continue;
    if (llvm::isa<llvm::Constant>(v) || rootCount[s.find(v)] > 1)
      active.insert(v);
  }
  for (const auto &kv : s.memory()) {
    if (kv.second)
      active.insert(kv.second);
  }
  for (const auto &kv : s.regionMemory()) {
    if (kv.second)
      active.insert(kv.second);
  }
  for (const auto &dq : s.disequalities()) {
    if (dq.first)
      active.insert(dq.first);
    if (dq.second)
      active.insert(dq.second);
  }
  for (const auto &kv : s.terms()) {
    if (kv.second)
      active.insert(kv.second);
    for (const llvm::Value *arg : kv.first.args) {
      if (arg)
        active.insert(arg);
    }
  }
  s.project(active);
  return s;
}

EqState EqDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb, const EqState &in) const {
  if (in.isBottom())
    return in;
  EqState out = in;
  for (llvm::Instruction &I : *bb) {
    if (I.isTerminator())
      break;
    if (I.getType()->isVoidTy())
      continue;
    out.ensure(&I);
  }
  return out;
}

EqState EqDomain::post(const Transition &t, const EqState &in) const {
  if (in.isBottom())
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;
  auto begin =
      t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (begin != t.source->end() && llvm::isa<llvm::PHINode>(*begin))
    ++begin;
  if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)) {
    EqState out = in;
    const llvm::Function &F = *t.source->getParent();
    const HeapRegionOracle *O = resolveOracle(F.getParent());
    const llvm::DataLayout &dl = F.getParent()->getDataLayout();
    for (auto it = begin; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (needsConservativeMemoryHavoc(I, O != nullptr)) {
        out.clearMemory();
        out.clearRegionMemory();
        out.bumpMemVersion();
      }
      if (llvm::isa<llvm::StoreInst>(&I)) {
        out.bumpMemVersion();
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (!CB->onlyReadsMemory())
          out.bumpMemVersion();
      }
      if (O) {
        if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
          const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
          if (ts.isScalable()) {
            out.eraseRegionMemoryIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
          } else {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, SI->getPointerOperand(), ts.getFixedSize(),
                SI->getValueOperand()->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets)
                out.havocRegionKey(rk);
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              out.eraseRegionMemoryIf([&](const RegionKey &k) {
                return !O->isStrictlyLocalTo(k.regionId, F);
              });
            }
          }
        } else if (llvm::isa<llvm::AllocaInst>(&I)) {
          ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            out.havocRegionId(ra.targets.front().regionId);
          }
        } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory) {
            out.eraseRegionMemoryIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
          } else {
            for (const RegionKey &mk : eff.modifiedRegions)
              out.havocRegionKey(mk);
          }
        }
      }
      if (I.getType()->isVoidTy())
        continue;
      out.isolate(&I);
    }
    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }
  EqState out = in;
  const llvm::Function &F = *t.source->getParent();
  const HeapRegionOracle *O = resolveOracle(F.getParent());
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();
  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O)
      return;
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      out.eraseRegionMemoryIf([&](const RegionKey &k) {
        return !O->isStrictlyLocalTo(k.regionId, F);
      });
    } else {
      for (const RegionKey &mk : eff.modifiedRegions)
        out.havocRegionKey(mk);
    }
  };
  for (auto it = begin; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.clearMemory();
      out.clearRegionMemory();
      out.bumpMemVersion();
    }
    if (I.getType()->isVoidTy()) {
      if (llvm::isa<llvm::StoreInst>(&I)) {
        out.bumpMemVersion();
        if (O) {
          auto *SI = llvm::cast<llvm::StoreInst>(&I);
          const llvm::Value *ptr = SI->getPointerOperand();
          const llvm::Value *val = SI->getValueOperand();
          const auto ts = dl.getTypeStoreSize(val->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra =
                O->resolveAccess(F, &I, ptr, ts.getFixedSize(), val->getType());
            if (!SI->isVolatile() && ra.canStrongUpdate()) {
              out.setRegionMemory(ra.targets.front(), val);
            } else if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets) {
                if (SI->isVolatile()) {
                  out.havocRegionKey(rk);
                } else {
                  const llvm::Value *cur = out.getRegionMemory(rk);
                  if (!cur || out.find(cur) != out.find(val))
                    out.havocRegionKey(rk);
                }
              }
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              out.eraseRegionMemoryIf([&](const RegionKey &k) {
                return !O->isStrictlyLocalTo(k.regionId, F);
              });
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
            out = refineForCondition(std::move(out), CB->getArgOperand(0), true);
            if (out.isBottom())
              return out;
          }
        }
        if (!isAssume) {
          if (!CB->onlyReadsMemory())
            out.bumpMemVersion();
          applyCallEffect(*CB);
        }
      }
      continue;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (!CB->onlyReadsMemory())
        out.bumpMemVersion();
      applyCallEffect(*CB);
    }
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      if (O && llvm::isa<llvm::AllocaInst>(&I)) {
        out.isolate(&I);
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          out.havocRegionId(ra.targets.front().regionId);
        }
      } else if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        const llvm::Value *ptr = LI->getPointerOperand();
        const llvm::Value *agreedRep = nullptr;
        bool ok = false;
        if (O) {
          const auto ts = dl.getTypeStoreSize(LI->getType());
          ok = !LI->isVolatile() && !ts.isScalable();
          if (ok) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, ptr, ts.getFixedSize(), LI->getType());
            if (ra.kind != AccessResolutionKind::ExactTargets ||
                ra.targets.empty()) {
              ok = false;
            } else {
              for (const RegionKey &r : ra.targets) {
                const llvm::Value *rep = out.getRegionMemory(r);
                if (!rep) {
                  ok = false;
                  break;
                }
                const llvm::Value *canon = out.find(rep);
                if (!agreedRep)
                  agreedRep = canon;
                else if (agreedRep != canon) {
                  ok = false;
                  break;
                }
              }
            }
          }
        }
        out.isolate(&I);
        if (ok && agreedRep && agreedRep != &I) {
          out.ensure(agreedRep);
          out.unite(&I, agreedRep);
        }
        if (const auto *name = singletonLoadSource(O, *LI)) {
          out.ensure(name);
          out.unite(&I, name);
        }
        if (!out.isBottom() && !LI->isVolatile() && !isUndefOrPoison(ptr)) {
          const unsigned bw = I.getType()->isIntegerTy()
                                  ? I.getType()->getIntegerBitWidth()
                                  : 0;
          HerbrandTerm ptrSelect;
          ptrSelect.kind = HerbrandTerm::kArraySelectKind;
          ptrSelect.bitWidth = bw;
          ptrSelect.memVersion = out.memVersion();
          ptrSelect.extraTag =
              static_cast<uint64_t>(reinterpret_cast<uintptr_t>(LI->getType()));
          ptrSelect.args = {ptr};
          out.registerTerm(std::move(ptrSelect), &I);
          if (!out.isBottom()) {
            if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(ptr)) {
              const llvm::Value *base = GEP->getPointerOperand();
              bool allValid = !isUndefOrPoison(base);
              llvm::SmallVector<const llvm::Value *, 2> selArgs;
              selArgs.reserve(1 + GEP->getNumIndices());
              selArgs.push_back(base);
              for (const llvm::Use &idx : GEP->indices()) {
                if (isUndefOrPoison(idx.get())) {
                  allValid = false;
                  break;
                }
                selArgs.push_back(idx.get());
              }
              if (allValid && selArgs.size() >= 2) {
                HerbrandTerm arrSelect;
                arrSelect.kind = HerbrandTerm::kArraySelectKind;
                arrSelect.bitWidth = bw;
                arrSelect.memVersion = out.memVersion();
                const uint64_t t1 = static_cast<uint64_t>(
                    reinterpret_cast<uintptr_t>(GEP->getSourceElementType()));
                const uint64_t t2 = static_cast<uint64_t>(
                    reinterpret_cast<uintptr_t>(LI->getType()));
                arrSelect.extraTag = t1 ^ (t2 * 0x9e3779b97f4a7c15ULL);
                arrSelect.args = std::move(selArgs);
                out.registerTerm(std::move(arrSelect), &I);
              }
            }
          }
        }
      } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        const llvm::Value *base = GEP->getPointerOperand();
        bool allZero = GEP->hasAllZeroIndices();
        if (!allZero) {
          allZero = true;
          for (const llvm::Use &idx : GEP->indices()) {
            const llvm::ConstantInt *ci = knownConstant(out, idx.get());
            if (!ci || !ci->isZero()) {
              allZero = false;
              break;
            }
          }
        }
        out.isolate(&I);
        if (allZero && !isUndefOrPoison(base)) {
          out.ensure(base);
          out.unite(&I, base);
        } else if (!isUndefOrPoison(base)) {
          bool allValid = true;
          HerbrandTerm term;
          term.kind = llvm::Instruction::GetElementPtr;
          term.bitWidth = 0;
          term.extraTag = static_cast<uint64_t>(
              reinterpret_cast<uintptr_t>(GEP->getSourceElementType()));
          term.args.reserve(1 + GEP->getNumIndices());
          term.args.push_back(base);
          for (const llvm::Use &idx : GEP->indices()) {
            if (isUndefOrPoison(idx.get())) {
              allValid = false;
              break;
            }
            term.args.push_back(idx.get());
          }
          if (allValid)
            out.registerTerm(std::move(term), &I);
        }
      } else if (const auto *FI = llvm::dyn_cast<llvm::FreezeInst>(&I)) {
        const llvm::Value *src = FI->getOperand(0);
        out.isolate(&I);
        if (!isUndefOrPoison(src)) {
          out.ensure(src);
          out.unite(&I, src);
        }
      } else if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
        const llvm::Value *src = Cast->getOperand(0);
        const llvm::ConstantInt *srcCI = knownConstant(out, src);
        const bool srcIsNullPtr =
            src->getType()->isPointerTy() &&
            src->getType()->getPointerAddressSpace() == 0 &&
            queryConstant(out, src) == std::optional<int64_t>(0);
        const llvm::Value *srcRep = out.find(src);
        out.isolate(&I);
        if (llvm::isa<llvm::BitCastInst>(Cast) &&
            ((src->getType()->isPointerTy() && I.getType()->isPointerTy()) ||
             (src->getType()->isIntegerTy() && I.getType()->isIntegerTy() &&
              src->getType()->getIntegerBitWidth() ==
                  I.getType()->getIntegerBitWidth()))) {
          if (!isUndefOrPoison(src)) {
            out.ensure(src);
            out.unite(&I, src);
          }
        } else if (llvm::isa<llvm::PtrToIntInst>(Cast) &&
                   I.getType()->isIntegerTy() &&
                   src->getType()->isPointerTy()) {
          const unsigned dstW = I.getType()->getIntegerBitWidth();
          const unsigned ptrW = dl.getPointerTypeSizeInBits(src->getType());
          if (srcIsNullPtr) {
            out.unite(&I, llvm::ConstantInt::get(I.getType(), 0));
          } else {
            const auto *I2P = llvm::dyn_cast<llvm::IntToPtrInst>(src);
            if (!I2P && srcRep != &I)
              I2P = llvm::dyn_cast_or_null<llvm::IntToPtrInst>(srcRep);
            if (I2P && I2P->getSrcTy()->isIntegerTy()) {
              const llvm::Value *orig = I2P->getOperand(0);
              const unsigned origW = I2P->getSrcTy()->getIntegerBitWidth();
              if (const auto *origC = knownConstant(out, orig)) {
                out.unite(&I, llvm::ConstantInt::get(
                                  I.getType(), origC->getValue()
                                                   .zextOrTrunc(ptrW)
                                                   .zextOrTrunc(dstW)));
              } else if (origW == dstW && origW <= ptrW &&
                         !isUndefOrPoison(orig)) {
                out.ensure(orig);
                out.unite(&I, orig);
              }
            }
          }
        } else if (llvm::isa<llvm::IntToPtrInst>(Cast) &&
                   I.getType()->isPointerTy() &&
                   src->getType()->isIntegerTy()) {
          const unsigned ptrW = dl.getPointerTypeSizeInBits(I.getType());
          if (srcCI) {
            if (srcCI->getValue().zextOrTrunc(ptrW).isZero() &&
                I.getType()->getPointerAddressSpace() == 0) {
              out.unite(&I, llvm::ConstantPointerNull::get(
                                llvm::cast<llvm::PointerType>(I.getType())));
            }
          } else {
            const auto *P2I = llvm::dyn_cast<llvm::PtrToIntInst>(src);
            if (!P2I && srcRep != &I)
              P2I = llvm::dyn_cast_or_null<llvm::PtrToIntInst>(srcRep);
            if (P2I && P2I->getSrcTy()->isPointerTy()) {
              const llvm::Value *orig = P2I->getOperand(0);
              const unsigned origPtrW =
                  dl.getPointerTypeSizeInBits(orig->getType());
              const unsigned intW = src->getType()->getIntegerBitWidth();
              if (origPtrW == ptrW && intW >= ptrW &&
                  orig->getType()->getPointerAddressSpace() ==
                      I.getType()->getPointerAddressSpace() &&
                  !isUndefOrPoison(orig)) {
                out.ensure(orig);
                out.unite(&I, orig);
              }
            }
          }
        } else if (srcCI && I.getType()->isIntegerTy()) {
          const unsigned dstW = I.getType()->getIntegerBitWidth();
          llvm::Constant *dstConst = nullptr;
          if (llvm::isa<llvm::ZExtInst>(Cast)) {
            dstConst = llvm::ConstantInt::get(
                I.getType(), srcCI->getValue().zext(dstW));
          } else if (llvm::isa<llvm::SExtInst>(Cast)) {
            dstConst = llvm::ConstantInt::get(
                I.getType(), srcCI->getValue().sext(dstW));
          } else if (llvm::isa<llvm::TruncInst>(Cast)) {
            dstConst = llvm::ConstantInt::get(
                I.getType(), srcCI->getValue().trunc(dstW));
          }
          if (dstConst)
            out.unite(&I, dstConst);
        }
        if (!out.isBottom() && !isUndefOrPoison(src) &&
            (llvm::isa<llvm::TruncInst>(Cast) ||
             llvm::isa<llvm::ZExtInst>(Cast) ||
             llvm::isa<llvm::SExtInst>(Cast) ||
             llvm::isa<llvm::BitCastInst>(Cast))) {
          HerbrandTerm term;
          term.kind = Cast->getOpcode();
          term.bitWidth = I.getType()->isIntegerTy()
                              ? I.getType()->getIntegerBitWidth()
                              : 0;
          term.extraTag = static_cast<uint64_t>(
              reinterpret_cast<uintptr_t>(Cast->getSrcTy()));
          term.args = {src};
          out.registerTerm(std::move(term), &I);
        }
      } else if (auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        const llvm::ConstantInt *condC =
            knownConstant(out, Sel->getCondition());
        const llvm::Value *rt = out.find(Sel->getTrueValue());
        const llvm::Value *rf = out.find(Sel->getFalseValue());
        out.isolate(&I);
        if (condC)
          out.unite(&I, condC->isZero() ? Sel->getFalseValue()
                                        : Sel->getTrueValue());
        else if (rt && rt == rf)
          out.unite(&I, rt);
      } else if (auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        const llvm::Value *op0 = Cmp->getOperand(0);
        const llvm::Value *op1 = Cmp->getOperand(1);
        const llvm::ConstantInt *lc = knownConstant(out, op0);
        const llvm::ConstantInt *rc = knownConstant(out, op1);
        const llvm::Value *r0 = out.find(op0);
        const llvm::Value *r1 = out.find(op1);
        const llvm::CmpInst::Predicate pred = Cmp->getPredicate();
        const bool knownNotEqual = !isUndefOrPoison(op0) &&
                                   !isUndefOrPoison(op1) &&
                                   out.areDefinitelyNotEqual(op0, op1);
        out.isolate(&I);
        if (I.getType()->isIntegerTy(1)) {
          if (lc && rc && lc->getBitWidth() == rc->getBitWidth()) {
            const bool res = evaluateAPIntPredicate(pred, lc->getValue(),
                                                    rc->getValue());
            out.unite(&I, llvm::ConstantInt::get(I.getType(), res ? 1 : 0));
          } else if (r0 && r0 == r1 &&
                     (op0->getType()->isIntegerTy() ||
                      op0->getType()->isPointerTy())) {
            switch (pred) {
            case llvm::CmpInst::ICMP_EQ:
            case llvm::CmpInst::ICMP_SLE:
            case llvm::CmpInst::ICMP_SGE:
            case llvm::CmpInst::ICMP_ULE:
            case llvm::CmpInst::ICMP_UGE:
              out.unite(&I, llvm::ConstantInt::get(I.getType(), 1));
              break;
            case llvm::CmpInst::ICMP_NE:
            case llvm::CmpInst::ICMP_SLT:
            case llvm::CmpInst::ICMP_SGT:
            case llvm::CmpInst::ICMP_ULT:
            case llvm::CmpInst::ICMP_UGT:
              out.unite(&I, llvm::ConstantInt::get(I.getType(), 0));
              break;
            default:
              break;
            }
          } else if (knownNotEqual) {
            if (pred == llvm::CmpInst::ICMP_NE)
              out.unite(&I, llvm::ConstantInt::get(I.getType(), 1));
            else if (pred == llvm::CmpInst::ICMP_EQ)
              out.unite(&I, llvm::ConstantInt::get(I.getType(), 0));
          }
        }
      } else if (auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        const llvm::Value *op0 = BO->getOperand(0);
        const llvm::Value *op1 = BO->getOperand(1);
        const llvm::ConstantInt *lc = knownConstant(out, op0);
        const llvm::ConstantInt *rc = knownConstant(out, op1);
        const llvm::Value *r0 = out.find(op0);
        const llvm::Value *r1 = out.find(op1);
        const bool sameOperands =
            r0 && r0 == r1 && !isUndefOrPoison(op0) && !isUndefOrPoison(op1);
        out.isolate(&I);
        if (BO->getType()->isIntegerTy() &&
            BO->getType()->getIntegerBitWidth() > 0) {
          const unsigned bw = BO->getType()->getIntegerBitWidth();
          const unsigned op = BO->getOpcode();
          auto uniteWith = [&](const llvm::Value *v) {
            if (!isUndefOrPoison(v) && v != &I) {
              out.ensure(v);
              out.unite(&I, v);
            }
          };
          auto uniteConst = [&](const llvm::APInt &val) {
            out.unite(&I, llvm::ConstantInt::get(I.getType(), val));
          };
          if (lc && rc && lc->getBitWidth() == bw && rc->getBitWidth() == bw) {
            const llvm::APInt &a = lc->getValue();
            const llvm::APInt &b = rc->getValue();
            switch (op) {
            case llvm::Instruction::Add:
              uniteConst(a + b);
              break;
            case llvm::Instruction::Sub:
              uniteConst(a - b);
              break;
            case llvm::Instruction::Mul:
              uniteConst(a * b);
              break;
            case llvm::Instruction::SDiv:
              if (!b.isZero() && !(a.isMinSignedValue() && b.isAllOnes()))
                uniteConst(a.sdiv(b));
              break;
            case llvm::Instruction::UDiv:
              if (!b.isZero())
                uniteConst(a.udiv(b));
              break;
            case llvm::Instruction::SRem:
              if (!b.isZero() && !(a.isMinSignedValue() && b.isAllOnes()))
                uniteConst(a.srem(b));
              break;
            case llvm::Instruction::URem:
              if (!b.isZero())
                uniteConst(a.urem(b));
              break;
            case llvm::Instruction::And:
              uniteConst(a & b);
              break;
            case llvm::Instruction::Or:
              uniteConst(a | b);
              break;
            case llvm::Instruction::Xor:
              uniteConst(a ^ b);
              break;
            case llvm::Instruction::Shl:
              if (b.ult(bw))
                uniteConst(a.shl(b));
              break;
            case llvm::Instruction::LShr:
              if (b.ult(bw))
                uniteConst(a.lshr(b));
              break;
            case llvm::Instruction::AShr:
              if (b.ult(bw))
                uniteConst(a.ashr(b));
              break;
            default:
              break;
            }
          } else {
            switch (op) {
            case llvm::Instruction::Add:
              if (rc && rc->isZero())
                uniteWith(op0);
              else if (lc && lc->isZero())
                uniteWith(op1);
              break;
            case llvm::Instruction::Sub:
              if (sameOperands)
                uniteConst(llvm::APInt(bw, 0));
              else if (rc && rc->isZero())
                uniteWith(op0);
              break;
            case llvm::Instruction::Mul:
              if ((lc && lc->isZero()) || (rc && rc->isZero()))
                uniteConst(llvm::APInt(bw, 0));
              else if (rc && rc->isOne())
                uniteWith(op0);
              else if (lc && lc->isOne())
                uniteWith(op1);
              break;
            case llvm::Instruction::SDiv:
              if (rc && rc->isOne() && bw > 1)
                uniteWith(op0);
              break;
            case llvm::Instruction::UDiv:
              if (rc && rc->isOne())
                uniteWith(op0);
              break;
            case llvm::Instruction::SRem:
              if (rc && rc->isOne() && bw > 1)
                uniteConst(llvm::APInt(bw, 0));
              break;
            case llvm::Instruction::URem:
              if (rc && rc->isOne())
                uniteConst(llvm::APInt(bw, 0));
              break;
            case llvm::Instruction::And:
              if ((lc && lc->isZero()) || (rc && rc->isZero()))
                uniteConst(llvm::APInt(bw, 0));
              else if (rc && rc->getValue().isAllOnes())
                uniteWith(op0);
              else if (lc && lc->getValue().isAllOnes())
                uniteWith(op1);
              else if (sameOperands)
                uniteWith(op0);
              break;
            case llvm::Instruction::Or:
              if ((lc && lc->getValue().isAllOnes()) ||
                  (rc && rc->getValue().isAllOnes()))
                uniteConst(llvm::APInt::getAllOnes(bw));
              else if (rc && rc->isZero())
                uniteWith(op0);
              else if (lc && lc->isZero())
                uniteWith(op1);
              else if (sameOperands)
                uniteWith(op0);
              break;
            case llvm::Instruction::Xor:
              if (sameOperands)
                uniteConst(llvm::APInt(bw, 0));
              else if (rc && rc->isZero())
                uniteWith(op0);
              else if (lc && lc->isZero())
                uniteWith(op1);
              break;
            case llvm::Instruction::Shl:
            case llvm::Instruction::LShr:
            case llvm::Instruction::AShr:
              if (rc && rc->isZero())
                uniteWith(op0);
              break;
            default:
              break;
            }
          }
          if (!out.isBottom() && !isUndefOrPoison(op0) &&
              !isUndefOrPoison(op1)) {
            switch (op) {
            case llvm::Instruction::Add:
            case llvm::Instruction::Sub:
            case llvm::Instruction::Mul:
            case llvm::Instruction::SDiv:
            case llvm::Instruction::UDiv:
            case llvm::Instruction::SRem:
            case llvm::Instruction::URem:
            case llvm::Instruction::And:
            case llvm::Instruction::Or:
            case llvm::Instruction::Xor:
            case llvm::Instruction::Shl:
            case llvm::Instruction::LShr:
            case llvm::Instruction::AShr: {
              HerbrandTerm term;
              term.kind = op;
              term.bitWidth = bw;
              term.args = {op0, op1};
              out.registerTerm(std::move(term), &I);
              break;
            }
            default:
              break;
            }
          }
        }
      } else {
        out.isolate(&I);
      }
      if (out.isBottom())
        return out;
    }
  }
  out = refineForTakenEdge(t, std::move(out));
  return applyIncomingPhis(t, std::move(out));
}

EqState EqDomain::postCall(const Transition &t,
                   const EqState &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  EqState projected;
  const llvm::Function *caller =
      t.source ? t.source->getParent() : t.call->getFunction();
  llvm::DenseMap<const llvm::Value *, const llvm::Value *> canonByRoot;
  auto bindNonLocal = [&](const llvm::Value *value) {
    if (!value || isFunctionLocalValue(caller, value))
      return;
    const llvm::Value *root = callerState.find(value);
    auto [it, inserted] = canonByRoot.try_emplace(root, value);
    if (!inserted && it->second != value) {
      projected.ensure(it->second);
      projected.ensure(value);
      projected.unite(value, it->second);
    }
  };
  for (const auto &kv : callerState.parent_)
    bindNonLocal(kv.first);
  for (const auto &kv : callerState.memory_.read()) {
    bindNonLocal(kv.second);
    const llvm::Value *root = callerState.find(kv.second);
    auto it = canonByRoot.find(root);
    const llvm::Value *rep =
        (it != canonByRoot.end())
            ? it->second
            : (!isFunctionLocalValue(caller, root) ? root : nullptr);
    if (rep) {
      projected.ensure(rep);
      projected.setMemory(kv.first, rep);
      canonByRoot.try_emplace(root, rep);
    }
  }
  const HeapRegionOracle *O =
      t.callee ? resolveOracle(t.callee->getParent())
               : (caller ? resolveOracle(caller->getParent()) : oracle_);
  const RegionCallFrame frame(O, t);
  for (const auto &kv : callerState.regionMemory()) {
    bindNonLocal(kv.second);
    auto key = frame.inputKey(kv.first);
    if (!key)
      continue;
    const llvm::Value *root = callerState.find(kv.second);
    auto it = canonByRoot.find(root);
    const llvm::Value *rep =
        (it != canonByRoot.end())
            ? it->second
            : (!isFunctionLocalValue(caller, root) ? root : nullptr);
    if (rep) {
      projected.ensure(rep);
      projected.constrainRegionMemory(*key, rep);
      canonByRoot.try_emplace(root, rep);
    }
  }
  unsigned actualIndex = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIndex >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(actualIndex);
    if (actual && !isFunctionLocalValue(caller, actual))
      bindNonLocal(actual);
    const llvm::Value *root = callerState.find(actual);
    auto [it, inserted] = canonByRoot.try_emplace(root, &formal);
    if (!inserted) {
      projected.ensure(&formal);
      projected.ensure(it->second);
      projected.unite(&formal, it->second);
    }
    ++actualIndex;
  }
  auto resolveProjected = [&](const llvm::Value *v) -> const llvm::Value * {
    if (!v)
      return nullptr;
    const llvm::Value *root = callerState.find(v);
    auto it = canonByRoot.find(root);
    if (it != canonByRoot.end())
      return it->second;
    return !isFunctionLocalValue(caller, root) ? root : nullptr;
  };
  for (const auto &dq : callerState.disequalities()) {
    const llvm::Value *r1 = resolveProjected(dq.first);
    const llvm::Value *r2 = resolveProjected(dq.second);
    if (r1 && r2) {
      projected.addDisequality(r1, r2);
      if (projected.isBottom())
        return projected;
    }
  }
  for (const auto &kv : callerState.terms()) {
    if (kv.first.isArraySelect())
      continue;
    const llvm::Value *rep = resolveProjected(kv.second);
    if (!rep)
      continue;
    HerbrandTerm mapped = kv.first;
    bool ok = true;
    for (const llvm::Value *&arg : mapped.args) {
      const llvm::Value *mArg = resolveProjected(arg);
      if (!mArg) {
        ok = false;
        break;
      }
      arg = mArg;
    }
    if (ok) {
      projected.registerTerm(std::move(mapped), rep);
      if (projected.isBottom())
        return projected;
    }
  }
  return projected;
}

EqState EqDomain::postReturn(const Transition &t, const EqState &callerState,
                     const EqState &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  EqState out = callerState;
  out.clearArrayTerms();
  out.bumpMemVersion();
  const llvm::Function *caller =
      t.source ? t.source->getParent()
               : (t.call ? t.call->getFunction() : nullptr);
  const llvm::Function *callee = t.callee;
  llvm::DenseMap<const llvm::Value *, const llvm::Value *> canonByRoot;
  auto bindSummaryNonLocal = [&](const llvm::Value *value) -> bool {
    if (!value || isFunctionLocalValue(callee, value))
      return true;
    const llvm::Value *root = calleeSummary.find(value);
    auto [it, inserted] = canonByRoot.try_emplace(root, value);
    if (!inserted && it->second != value) {
      out.ensure(it->second);
      out.ensure(value);
      out.unite(value, it->second);
      if (out.isBottom())
        return false;
    }
    return true;
  };
  for (const auto &kv : calleeSummary.parent_) {
    if (!bindSummaryNonLocal(kv.first))
      return out;
  }
  for (const auto &kv : calleeSummary.memory_.read()) {
    if (!bindSummaryNonLocal(kv.second))
      return out;
  }
  for (const auto &kv : calleeSummary.regionMemory()) {
    if (!bindSummaryNonLocal(kv.second))
      return out;
  }
  // Map callee formal arguments to caller actual arguments as fallback
  // representatives when a formal's class has no non-local representative,
  // so returning (or storing) a formal argument preserves caller-local
  // equalities (`ret == %x`) without contradicting synthetic summaries.
  if (t.call && callee) {
    unsigned actualIndex = 0;
    for (const llvm::Argument &formal : callee->args()) {
      if (actualIndex >= t.call->arg_size())
        break;
      const llvm::Value *actual = t.call->getArgOperand(actualIndex);
      ++actualIndex;
      if (!actual || actual == t.call || isUndefOrPoison(actual))
        continue;
      const llvm::Value *root = calleeSummary.find(&formal);
      if (canonByRoot.find(root) == canonByRoot.end())
        canonByRoot.try_emplace(root, actual);
    }
  }
  out.clearMemory();
  for (const auto &kv : calleeSummary.memory()) {
    if (isFunctionLocalValue(callee, kv.first))
      continue;
    const llvm::Value *root = calleeSummary.find(kv.second);
    auto it = canonByRoot.find(root);
    const llvm::Value *rep =
        (it != canonByRoot.end())
            ? it->second
            : (!isFunctionLocalValue(callee, root) ? root : nullptr);
    if (rep) {
      out.ensure(rep);
      out.setMemory(kv.first, rep);
    }
  }
  out.clearRegionMemory();
  const HeapRegionOracle *O =
      callee ? resolveOracle(callee->getParent()) : oracle_;
  const RegionCallFrame frame(O, t);
  for (const auto &kv : calleeSummary.regionMemory()) {
    auto key = frame.outputKey(kv.first);
    if (!key)
      continue;
    const llvm::Value *root = calleeSummary.find(kv.second);
    auto it = canonByRoot.find(root);
    const llvm::Value *rep =
        (it != canonByRoot.end())
            ? it->second
            : (!isFunctionLocalValue(callee, root) ? root : nullptr);
    if (rep) {
      out.ensure(rep);
      out.constrainRegionMemory(*key, rep);
    }
  }
  if (O && caller) {
    for (const auto &kv : callerState.regionMemory()) {
      if (frame.preserved(kv.first)) {
        const llvm::Value *rep = callerState.find(kv.second);
        if (rep) {
          out.ensure(rep);
          out.constrainRegionMemory(kv.first, rep);
        }
      }
    }
  }
  auto resolveCalleeValue = [&](const llvm::Value *v) -> const llvm::Value * {
    if (!v)
      return nullptr;
    const llvm::Value *root = calleeSummary.find(v);
    auto it = canonByRoot.find(root);
    if (it != canonByRoot.end())
      return it->second;
    return !isFunctionLocalValue(callee, root) ? root : nullptr;
  };
  for (const auto &dq : calleeSummary.disequalities()) {
    const llvm::Value *r1 = resolveCalleeValue(dq.first);
    const llvm::Value *r2 = resolveCalleeValue(dq.second);
    if (r1 && r2) {
      out.addDisequality(r1, r2);
      if (out.isBottom())
        return out;
    }
  }
  for (const auto &kv : calleeSummary.terms()) {
    if (kv.first.isArraySelect())
      continue;
    const llvm::Value *rep = resolveCalleeValue(kv.second);
    if (!rep)
      continue;
    HerbrandTerm mapped = kv.first;
    bool ok = true;
    for (const llvm::Value *&arg : mapped.args) {
      const llvm::Value *mArg = resolveCalleeValue(arg);
      if (!mArg) {
        ok = false;
        break;
      }
      arg = mArg;
    }
    if (ok) {
      out.registerTerm(std::move(mapped), rep);
      if (out.isBottom())
        return out;
    }
  }
  if (t.call && !t.call->getType()->isVoidTy())
    out.isolate(t.call);
  if (t.call && callee && !t.call->getType()->isVoidTy()) {
    out.ensure(t.call);
    if (const llvm::Value *rep =
            returnedRepresentative(*callee, calleeSummary, canonByRoot)) {
      out.ensure(rep);
      out.unite(t.call, rep);
    }
  }
  return out;
}

std::optional<int64_t> EqDomain::queryConstant(const EqState &state,
                                              const llvm::Value *v) {
  if (state.isBottom() || !v)
    return std::nullopt;
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
    return CPN->getType()->getPointerAddressSpace() == 0
               ? std::optional<int64_t>(0)
               : std::nullopt;
  }
  const llvm::Value *rep = state.find(v);
  if (const auto *CPN = llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(rep)) {
    return CPN->getType()->getPointerAddressSpace() == 0
               ? std::optional<int64_t>(0)
               : std::nullopt;
  }
  if (state.hasNullPointer_ && v->getType()->isPointerTy() &&
      v->getType()->getPointerAddressSpace() == 0) {
    for (const auto &kv : state.parent_)
      if (const auto *null = llvm::dyn_cast<llvm::ConstantPointerNull>(kv.first))
        if (null->getType()->getPointerAddressSpace() == 0 &&
            state.find(null) == rep)
          return int64_t{0};
  }
  const llvm::ConstantInt *ci = state.knownInteger(v);
  if (!ci || ci->getBitWidth() > 64)
    return std::nullopt;
  if (ci->getBitWidth() == 1)
    return ci->isZero() ? int64_t{0} : int64_t{1};
  return ci->getSExtValue();
}

bool EqDomain::isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V) {
  if (!F || !V)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
    return A->getParent() == F;
  return false;
}

void EqDomain::copyEquality(EqState &out, const EqState &in,
                           const llvm::Value *value) {
  if (!value)
    return;
  const llvm::Value *rep = in.find(value);
  if (rep == value)
    return;
  out.ensure(value);
  out.ensure(rep);
  out.unite(value, rep);
}

bool EqDomain::evaluateAPIntPredicate(llvm::CmpInst::Predicate predicate,
                                       const llvm::APInt &lhs,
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

EqState EqDomain::refineForPredicate(EqState out, const llvm::ICmpInst &cmp,
                                    bool truthy) {
  const llvm::Value *lhsValue = cmp.getOperand(0);
  const llvm::Value *rhsValue = cmp.getOperand(1);
  const auto *lhsConst = knownConstant(out, lhsValue);
  const auto *rhsConst = knownConstant(out, rhsValue);
  llvm::CmpInst::Predicate predicate = cmp.getPredicate();
  if (!truthy)
    predicate = cmp.getInversePredicate();

  if (lhsConst && rhsConst) {
    if (lhsConst->getBitWidth() != rhsConst->getBitWidth())
      return out;
    return evaluateAPIntPredicate(predicate, lhsConst->getValue(),
                                  rhsConst->getValue())
               ? out
               : bottomState();
  }

  const bool equalClass =
      !isUndefOrPoison(lhsValue) && !isUndefOrPoison(rhsValue) &&
      out.find(lhsValue) == out.find(rhsValue);

  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    out.ensure(lhsValue);
    out.ensure(rhsValue);
    out.unite(lhsValue, rhsValue);
    return out;
  case llvm::CmpInst::ICMP_NE:
  case llvm::CmpInst::ICMP_SLT:
  case llvm::CmpInst::ICMP_SGT:
  case llvm::CmpInst::ICMP_ULT:
  case llvm::CmpInst::ICMP_UGT:
    if (equalClass)
      return bottomState();
    if (predicate == llvm::CmpInst::ICMP_ULT && rhsConst && rhsConst->isZero())
      return bottomState();
    if (predicate == llvm::CmpInst::ICMP_UGT && lhsConst && lhsConst->isZero())
      return bottomState();
    if (!isUndefOrPoison(lhsValue) && !isUndefOrPoison(rhsValue)) {
      out.addDisequality(lhsValue, rhsValue);
      if (out.isBottom())
        return out;
    }
    return out;
  case llvm::CmpInst::ICMP_SLE:
  case llvm::CmpInst::ICMP_SGE:
    if (equalClass)
      return out;
    return out;
  case llvm::CmpInst::ICMP_ULE:
    if (equalClass)
      return out;
    if (rhsConst && rhsConst->isZero()) {
      out.ensure(lhsValue);
      out.ensure(rhsConst);
      out.unite(lhsValue, rhsConst);
    }
    return out;
  case llvm::CmpInst::ICMP_UGE:
    if (equalClass)
      return out;
    if (lhsConst && lhsConst->isZero()) {
      out.ensure(rhsValue);
      out.ensure(lhsConst);
      out.unite(rhsValue, lhsConst);
    }
    return out;
  default:
    return out;
  }
}

EqState EqDomain::refineForCondition(EqState out, const llvm::Value *condition,
                                    bool truthy, unsigned depth) {
  if (out.isBottom() || !condition)
    return out;
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition))
    return (!constant->isZero() == truthy) ? out : bottomState();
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
          const llvm::ConstantInt *c0 = knownConstant(out, op0);
          const llvm::ConstantInt *c1 = knownConstant(out, op1);
          if (c0 && !c0->isZero()) {
            out = refineForCondition(std::move(out), op1, false, depth + 1);
            if (out.isBottom())
              return out;
          } else if (c1 && !c1->isZero()) {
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
          const llvm::ConstantInt *c0 = knownConstant(out, op0);
          const llvm::ConstantInt *c1 = knownConstant(out, op1);
          if (c0 && c0->isZero()) {
            out = refineForCondition(std::move(out), op1, true, depth + 1);
            if (out.isBottom())
              return out;
          } else if (c1 && c1->isZero()) {
            out = refineForCondition(std::move(out), op0, true, depth + 1);
            if (out.isBottom())
              return out;
          }
        }
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        const llvm::ConstantInt *c0 = knownConstant(out, op0);
        const llvm::ConstantInt *c1 = knownConstant(out, op1);
        if (c0) {
          out = refineForCondition(std::move(out), op1,
                                   !c0->isZero() ? !truthy : truthy, depth + 1);
          if (out.isBottom())
            return out;
        } else if (c1) {
          out = refineForCondition(std::move(out), op0,
                                   !c1->isZero() ? !truthy : truthy, depth + 1);
          if (out.isBottom())
            return out;
        } else if (!truthy) {
          if (!isUndefOrPoison(op0) && !isUndefOrPoison(op1)) {
            out.ensure(op0);
            out.ensure(op1);
            out.unite(op0, op1);
            if (out.isBottom())
              return out;
          }
        } else if (!isUndefOrPoison(op0) && !isUndefOrPoison(op1)) {
          out.addDisequality(op0, op1);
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
      if (const auto *known = knownConstant(out, condition)) {
        return (!known->isZero() == truthy) ? out : bottomState();
      }
      out.ensure(condition);
      out.unite(condition,
                llvm::ConstantInt::get(condition->getType(),
                                       truthy ? uint64_t{1} : uint64_t{0}));
      return out;
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      out = refineForCondition(std::move(out), sext->getOperand(0), truthy,
                               depth + 1);
      if (out.isBottom())
        return out;
      if (const auto *known = knownConstant(out, condition)) {
        return (!known->isZero() == truthy) ? out : bottomState();
      }
      out.ensure(condition);
      out.unite(condition, llvm::ConstantInt::get(
                               condition->getType(),
                               truthy ? static_cast<uint64_t>(-1) : 0,
                               /*isSigned=*/true));
      return out;
    }
  }

  if (const auto *known = knownConstant(out, condition))
    return (!known->isZero() == truthy) ? out : bottomState();
  if (const auto c = queryConstant(out, condition))
    return ((*c != 0) == truthy) ? out : bottomState();

  if (!truthy) {
    if (condition->getType()->isIntegerTy()) {
      out.ensure(condition);
      out.unite(condition, llvm::ConstantInt::get(condition->getType(), 0));
    } else if (auto *pt = llvm::dyn_cast<llvm::PointerType>(
                   condition->getType())) {
      if (pt->getAddressSpace() == 0) {
        out.ensure(condition);
        out.unite(condition, llvm::ConstantPointerNull::get(
                                 const_cast<llvm::PointerType *>(pt)));
      }
    }
    return out;
  }

  if (condition->getType()->isIntegerTy(1)) {
    out.ensure(condition);
    out.unite(condition, llvm::ConstantInt::getTrue(condition->getContext()));
  } else if (condition->getType()->isIntegerTy()) {
    out.addDisequality(condition,
                       llvm::ConstantInt::get(condition->getType(), 0));
  } else if (auto *pt =
                 llvm::dyn_cast<llvm::PointerType>(condition->getType())) {
    if (pt->getAddressSpace() == 0) {
      out.addDisequality(condition, llvm::ConstantPointerNull::get(
                                        const_cast<llvm::PointerType *>(pt)));
    }
  }
  return out;
}

EqState EqDomain::refineForSwitch(const Transition &t, EqState out,
                                 const llvm::SwitchInst &switchInst) {
  const llvm::BasicBlock *target = t.target;
  if (!target)
    return out;
  const llvm::Value *cond = switchInst.getCondition();
  const llvm::ConstantInt *known = knownConstant(out, cond);

  if (switchInst.getDefaultDest() == target) {
    for (const auto &caseHandle : switchInst.cases()) {
      if (caseHandle.getCaseSuccessor() == target)
        continue;
      const llvm::ConstantInt *caseVal = caseHandle.getCaseValue();
      if (known && known->getBitWidth() == caseVal->getBitWidth() &&
          known->getValue().eq(caseVal->getValue()))
        return bottomState();
      if (!isUndefOrPoison(cond)) {
        out.addDisequality(cond, caseVal);
        if (out.isBottom())
          return out;
      }
    }
    return out;
  }

  std::vector<const llvm::ConstantInt *> matchedCases;
  for (const auto &caseHandle : switchInst.cases()) {
    if (caseHandle.getCaseSuccessor() != target)
      continue;
    matchedCases.push_back(caseHandle.getCaseValue());
  }

  if (matchedCases.empty())
    return out;
  if (known) {
    for (const llvm::ConstantInt *caseVal : matchedCases) {
      if (known->getBitWidth() == caseVal->getBitWidth() &&
          known->getValue().eq(caseVal->getValue()))
        return out;
    }
    if (known->getBitWidth() == matchedCases.front()->getBitWidth())
      return bottomState();
    return out;
  }
  if (!isUndefOrPoison(cond)) {
    bool anyPossible = false;
    for (const llvm::ConstantInt *caseVal : matchedCases) {
      if (!out.areDefinitelyNotEqual(cond, caseVal)) {
        anyPossible = true;
        break;
      }
    }
    if (!anyPossible)
      return bottomState();
  }
  if (matchedCases.size() == 1) {
    out.ensure(cond);
    out.unite(cond, matchedCases.front());
  }
  return out;
}

EqState EqDomain::refineForTakenEdge(const Transition &t, EqState out) {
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

const llvm::Value * EqDomain::returnedRepresentative(
      const llvm::Function &callee, const EqState &summary,
      const llvm::DenseMap<const llvm::Value *, const llvm::Value *>
          &canonByRoot) {
  const llvm::Value *commonRoot = nullptr;
  const llvm::Value *fallbackNonLocal = nullptr;
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const llvm::Value *rv = ret->getReturnValue();
    const llvm::Value *root = summary.find(rv);
    if (!sawReturn) {
      commonRoot = root;
      if (!isFunctionLocalValue(&callee, rv))
        fallbackNonLocal = rv;
      sawReturn = true;
      continue;
    }
    if (commonRoot != root)
      return nullptr;
  }
  if (!sawReturn)
    return nullptr;
  auto it = canonByRoot.find(commonRoot);
  if (it != canonByRoot.end())
    return it->second;
  if (!isFunctionLocalValue(&callee, commonRoot))
    return commonRoot;
  return fallbackNonLocal;
}

const llvm::Value * EqDomain::incomingValueForPredecessor(const llvm::PHINode &phi,
                              const llvm::BasicBlock *pred) {
  if (!pred)
    return nullptr;
  const int index =
      phi.getBasicBlockIndex(const_cast<llvm::BasicBlock *>(pred));
  if (index < 0)
    return nullptr;
  return phi.getIncomingValue(static_cast<unsigned>(index));
}

EqState EqDomain::applyIncomingPhis(const Transition &t, EqState out) {
  if (out.isBottom())
    return out;
  if (!t.source || !t.target || !t.landsAtBlockEntry())
    return out;
  llvm::SmallVector<std::pair<const llvm::PHINode *, const llvm::Value *>, 8>
      phis;
  llvm::SmallPtrSet<const llvm::Value *, 16> targetPhiSet;
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    phis.emplace_back(phi, incomingValueForPredecessor(*phi, t.source));
    targetPhiSet.insert(phi);
  }
  if (phis.empty())
    return out;
  llvm::SmallVector<std::pair<const llvm::PHINode *, const llvm::Value *>, 8>
      assignments;
  assignments.reserve(phis.size());
  llvm::DenseMap<const llvm::Value *, const llvm::Value *> nonPhiRep;
  nonPhiRep.reserve(phis.size() + out.parent_.size());
  for (const auto &entry : phis) {
    if (!entry.second) {
      assignments.emplace_back(entry.first, nullptr);
      continue;
    }
    const llvm::Value *oldRoot = out.find(entry.second);
    assignments.emplace_back(entry.first, oldRoot);
    if (!targetPhiSet.count(oldRoot)) {
      nonPhiRep.try_emplace(oldRoot, oldRoot);
    }
  }
  for (const auto &kv : out.parent_) {
    if (targetPhiSet.count(kv.first))
      continue;
    const llvm::Value *r = out.find(kv.first);
    nonPhiRep.try_emplace(r, kv.first);
  }
  for (const auto &kv : out.memory_.read()) {
    if (!targetPhiSet.count(kv.second))
      nonPhiRep.try_emplace(out.find(kv.second), kv.second);
  }
  for (const auto &kv : out.regionMemory()) {
    if (!targetPhiSet.count(kv.second))
      nonPhiRep.try_emplace(out.find(kv.second), kv.second);
  }
  // Snapshot disequalities referencing old roots that may be overwritten by
  // target PHIs (e.g. PHI swap cycles).
  const auto savedDiseqs = out.disequalities();
  for (const auto &entry : phis)
    out.isolate(entry.first);
  for (const auto &kv : assignments) {
    if (!kv.second)
      continue;
    auto repIt = nonPhiRep.find(kv.second);
    if (repIt != nonPhiRep.end()) {
      out.ensure(kv.first);
      out.ensure(repIt->second);
      out.unite(kv.first, repIt->second);
    } else {
      nonPhiRep.try_emplace(kv.second, kv.first);
    }
  }
  if (!savedDiseqs.empty()) {
    for (const auto &dq : savedDiseqs) {
      auto it1 = nonPhiRep.find(dq.first);
      auto it2 = nonPhiRep.find(dq.second);
      const llvm::Value *r1 = (it1 != nonPhiRep.end()) ? it1->second : nullptr;
      const llvm::Value *r2 = (it2 != nonPhiRep.end()) ? it2->second : nullptr;
      if (r1 && r2) {
        out.addDisequality(r1, r2);
        if (out.isBottom())
          return out;
      }
    }
  }
  return out;
}

const HeapRegionOracle * EqDomain::resolveOracle(const llvm::Module *M) const {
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
