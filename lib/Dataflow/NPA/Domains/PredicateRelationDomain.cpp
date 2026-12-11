#include "Dataflow/NPA/Domains/PredicateRelationDomain.h"

#include "CUDD/cudd.h"

#include <llvm/ADT/DenseMap.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

namespace npa {

struct PredicateFormula::Impl {
  enum class Kind {
    Constant,
    Variable,
    Not,
    And,
    Or,
    Xor,
    Implies,
    Eq,
    Neq,
    Ite
  };

  explicit Impl(bool value_in) : kind(Kind::Constant), bool_value(value_in) {}
  Impl(unsigned predicate_in, PredicateVariableVersion version_in)
      : kind(Kind::Variable), predicate(predicate_in), version(version_in) {}
  Impl(Kind kind_in, std::shared_ptr<const Impl> lhs_in,
       std::shared_ptr<const Impl> rhs_in = nullptr,
       std::shared_ptr<const Impl> extra_in = nullptr)
      : kind(kind_in), lhs(std::move(lhs_in)), rhs(std::move(rhs_in)),
        extra(std::move(extra_in)) {}

  Kind kind;
  bool bool_value = false;
  unsigned predicate = 0;
  PredicateVariableVersion version = PredicateVariableVersion::Current;
  std::shared_ptr<const Impl> lhs;
  std::shared_ptr<const Impl> rhs;
  std::shared_ptr<const Impl> extra;
};

struct PredicateRelation::Impl {
  Impl(unsigned predicate_count_in, DdNode *root)
      : predicate_count(predicate_count_in), bdd(root) {}
  ~Impl();
  unsigned predicate_count = 0;
  DdNode *bdd = nullptr;
};

struct PredicateTensorRelation::Impl {
  Impl(unsigned predicate_count_in, DdNode *root)
      : predicate_count(predicate_count_in), bdd(root) {}
  ~Impl();
  unsigned predicate_count = 0;
  DdNode *bdd = nullptr;
};

namespace {

enum class BaseVarGroup { Next = 0, Cur = 1, Mid = 2 };
enum class TensorVarGroup {
  APrime = 0,
  A = 1,
  B = 2,
  BPrime = 3,
  TmpA = 4,
  TmpB = 5,
};

constexpr unsigned kMaxMaterializePredicatesRelation = 12;
constexpr unsigned kMaxMaterializePredicatesTensor = 6;

unsigned &configuredPredicateCountRef() {
  static unsigned count = 0;
  return count;
}

unsigned &configuredLocalPredicateCountRef() {
  static unsigned count = 0;
  return count;
}

std::atomic<std::uint64_t> &configurationEpochRef() {
  static std::atomic<std::uint64_t> epoch{1};
  return epoch;
}

std::vector<bool> &configuredLocalPredicateMaskRef() {
  static std::vector<bool> mask;
  return mask;
}

unsigned activePredicateCount() {
  const unsigned count = configuredPredicateCountRef();
  assert(count > 0 &&
         "PredicateRelationDomain::configure must be called first");
  return count;
}

unsigned activeLocalPredicateCount() {
  const unsigned local_count = configuredLocalPredicateCountRef();
  assert(local_count <= activePredicateCount());
  return local_count;
}

unsigned activeGlobalPredicateCount() {
  return activePredicateCount() - activeLocalPredicateCount();
}

const std::vector<bool> &activeLocalPredicateMask() {
  const auto &mask = configuredLocalPredicateMaskRef();
  assert(mask.size() == activePredicateCount() &&
         "PredicateRelationDomain::configure must initialize the local mask");
  return mask;
}

bool isConfiguredLocalPredicate(unsigned predicate) {
  const auto &mask = activeLocalPredicateMask();
  assert(predicate < mask.size());
  return mask[predicate];
}

unsigned baseVarIndex(unsigned predicate, BaseVarGroup group) {
  return predicate * 3 + static_cast<unsigned>(group);
}

unsigned tensorVarIndex(unsigned predicate, TensorVarGroup group) {
  return predicate * 6 + static_cast<unsigned>(group);
}

unsigned baseTotalVars(unsigned predicate_count) { return predicate_count * 3; }

unsigned tensorTotalVars(unsigned predicate_count) {
  return predicate_count * 6;
}

template <typename Fn> DdNode *withRef(DdManager *manager, Fn &&fn) {
  (void)manager;
  DdNode *node = fn();
  Cudd_Ref(node);
  return node;
}

DdNode *logicZero(DdManager *manager) { return Cudd_ReadLogicZero(manager); }

DdNode *logicOne(DdManager *manager) { return Cudd_ReadOne(manager); }

DdNode *bddAnd(DdManager *manager, DdNode *lhs, DdNode *rhs) {
  return withRef(manager, [&] { return Cudd_bddAnd(manager, lhs, rhs); });
}

DdNode *bddOr(DdManager *manager, DdNode *lhs, DdNode *rhs) {
  return withRef(manager, [&] { return Cudd_bddOr(manager, lhs, rhs); });
}

DdNode *bddXnor(DdManager *manager, DdNode *lhs, DdNode *rhs) {
  DdNode *xor_node =
      withRef(manager, [&] { return Cudd_bddXor(manager, lhs, rhs); });
  DdNode *xnor_node = withRef(manager, [&] { return Cudd_Not(xor_node); });
  Cudd_RecursiveDeref(manager, xor_node);
  return xnor_node;
}

struct ManagerState {
  DdManager *base_manager = nullptr;
  DdManager *tensor_manager = nullptr;
  DdNode *base_one_bdd = nullptr;
  DdNode *base_mid_cube = nullptr;
  std::vector<int> perm_next_to_mid;
  std::vector<int> perm_cur_to_mid;
  std::vector<int> perm_cur_next_swap;

  std::uint64_t cached_local_base_epoch = 0;
  DdNode *cached_base_local_cube = nullptr;
  DdNode *cached_base_local_eq = nullptr;

  DdNode *tensor_one_bdd = nullptr;
  DdNode *tensor_tmp_cube = nullptr;
  DdNode *tensor_readout_eq = nullptr;
  DdNode *tensor_readout_cube = nullptr;
  std::vector<int> perm_tensor_outer_to_tmp;
  std::vector<int> perm_tensor_inner_to_tmp;

  std::uint64_t cached_local_tensor_epoch = 0;
  DdNode *cached_tensor_local_match_in = nullptr;
  DdNode *cached_tensor_local_cube = nullptr;
  DdNode *cached_tensor_local_eq_out = nullptr;
};

ManagerState &managerState(unsigned predicate_count) {
  static constexpr unsigned kFastCap = 128;
  static std::array<std::atomic<ManagerState *>, kFastCap> fast_states{};
  if (predicate_count < kFastCap) {
    ManagerState *ptr =
        fast_states[predicate_count].load(std::memory_order_acquire);
    if (ptr)
      return *ptr;
  }
  static std::mutex mu;
  static std::unordered_map<unsigned, std::unique_ptr<ManagerState>> states;
  std::lock_guard<std::mutex> lock(mu);
  if (predicate_count < kFastCap) {
    ManagerState *ptr =
        fast_states[predicate_count].load(std::memory_order_relaxed);
    if (ptr)
      return *ptr;
    auto *owned = new ManagerState();
    states[predicate_count].reset(owned);
    fast_states[predicate_count].store(owned, std::memory_order_release);
    return *owned;
  }
  auto &slot = states[predicate_count];
  if (!slot)
    slot = std::make_unique<ManagerState>();
  return *slot;
}

DdManager *getBaseManager(unsigned predicate_count) {
  ManagerState &state = managerState(predicate_count);
  if (state.base_manager && state.base_mid_cube)
    return state.base_manager;
  static std::mutex mu;
  std::lock_guard<std::mutex> lock(mu);
  if (!state.base_manager) {
    state.base_manager = Cudd_Init(baseTotalVars(predicate_count), 0,
                                   CUDD_UNIQUE_SLOTS, CUDD_CACHE_SLOTS, 0);
    DdManager *mgr = state.base_manager;
    const unsigned total = baseTotalVars(predicate_count);
    state.perm_next_to_mid.resize(total);
    state.perm_cur_to_mid.resize(total);
    state.perm_cur_next_swap.resize(total);
    for (unsigned i = 0; i < total; ++i) {
      state.perm_next_to_mid[i] = static_cast<int>(i);
      state.perm_cur_to_mid[i] = static_cast<int>(i);
      state.perm_cur_next_swap[i] = static_cast<int>(i);
    }
    for (unsigned p = 0; p < predicate_count; ++p) {
      const int cur = static_cast<int>(baseVarIndex(p, BaseVarGroup::Cur));
      const int next = static_cast<int>(baseVarIndex(p, BaseVarGroup::Next));
      const int mid = static_cast<int>(baseVarIndex(p, BaseVarGroup::Mid));
      std::swap(state.perm_next_to_mid[next], state.perm_next_to_mid[mid]);
      std::swap(state.perm_cur_to_mid[cur], state.perm_cur_to_mid[mid]);
      std::swap(state.perm_cur_next_swap[cur], state.perm_cur_next_swap[next]);
    }

    DdNode *id = logicOne(mgr);
    Cudd_Ref(id);
    std::vector<DdNode *> midVars(predicate_count);
    std::vector<int> phase(predicate_count, 1);
    for (unsigned p = 0; p < predicate_count; ++p) {
      DdNode *eq = bddXnor(
          mgr, Cudd_bddIthVar(mgr, static_cast<int>(baseVarIndex(p, BaseVarGroup::Cur))),
          Cudd_bddIthVar(mgr, static_cast<int>(baseVarIndex(p, BaseVarGroup::Next))));
      DdNode *tmp = bddAnd(mgr, id, eq);
      Cudd_RecursiveDeref(mgr, eq);
      Cudd_RecursiveDeref(mgr, id);
      id = tmp;
      midVars[p] =
          Cudd_bddIthVar(mgr, static_cast<int>(baseVarIndex(p, BaseVarGroup::Mid)));
    }
    state.base_one_bdd = id;
    state.base_mid_cube = withRef(mgr, [&] {
      return Cudd_bddComputeCube(mgr, midVars.data(), phase.data(),
                                 static_cast<int>(midVars.size()));
    });
  }
  return state.base_manager;
}

DdManager *getTensorManager(unsigned predicate_count) {
  ManagerState &state = managerState(predicate_count);
  if (state.tensor_manager && state.tensor_readout_cube)
    return state.tensor_manager;
  static std::mutex mu;
  std::lock_guard<std::mutex> lock(mu);
  if (!state.tensor_manager) {
    state.tensor_manager = Cudd_Init(tensorTotalVars(predicate_count), 0,
                                     CUDD_UNIQUE_SLOTS, CUDD_CACHE_SLOTS, 0);
    DdManager *mgr = state.tensor_manager;
    const unsigned total = tensorTotalVars(predicate_count);
    state.perm_tensor_outer_to_tmp.resize(total);
    state.perm_tensor_inner_to_tmp.resize(total);
    for (unsigned i = 0; i < total; ++i) {
      state.perm_tensor_outer_to_tmp[i] = static_cast<int>(i);
      state.perm_tensor_inner_to_tmp[i] = static_cast<int>(i);
    }
    for (unsigned p = 0; p < predicate_count; ++p) {
      const int a = static_cast<int>(tensorVarIndex(p, TensorVarGroup::A));
      const int bp = static_cast<int>(tensorVarIndex(p, TensorVarGroup::BPrime));
      const int ap = static_cast<int>(tensorVarIndex(p, TensorVarGroup::APrime));
      const int b = static_cast<int>(tensorVarIndex(p, TensorVarGroup::B));
      const int ta = static_cast<int>(tensorVarIndex(p, TensorVarGroup::TmpA));
      const int tb = static_cast<int>(tensorVarIndex(p, TensorVarGroup::TmpB));
      std::swap(state.perm_tensor_outer_to_tmp[a],
                state.perm_tensor_outer_to_tmp[ta]);
      std::swap(state.perm_tensor_outer_to_tmp[bp],
                state.perm_tensor_outer_to_tmp[tb]);
      std::swap(state.perm_tensor_inner_to_tmp[ap],
                state.perm_tensor_inner_to_tmp[ta]);
      std::swap(state.perm_tensor_inner_to_tmp[b],
                state.perm_tensor_inner_to_tmp[tb]);
    }

    DdNode *id = logicOne(mgr);
    Cudd_Ref(id);
    DdNode *ro_eq = logicOne(mgr);
    Cudd_Ref(ro_eq);
    std::vector<DdNode *> tmpVars;
    std::vector<DdNode *> roVars;
    tmpVars.reserve(predicate_count * 2);
    roVars.reserve(predicate_count * 2);
    std::vector<int> phase(predicate_count * 2, 1);

    for (unsigned p = 0; p < predicate_count; ++p) {
      DdNode *v_ap = Cudd_bddIthVar(
          mgr, static_cast<int>(tensorVarIndex(p, TensorVarGroup::APrime)));
      DdNode *v_a = Cudd_bddIthVar(
          mgr, static_cast<int>(tensorVarIndex(p, TensorVarGroup::A)));
      DdNode *v_b = Cudd_bddIthVar(
          mgr, static_cast<int>(tensorVarIndex(p, TensorVarGroup::B)));
      DdNode *v_bp = Cudd_bddIthVar(
          mgr, static_cast<int>(tensorVarIndex(p, TensorVarGroup::BPrime)));
      DdNode *v_ta = Cudd_bddIthVar(
          mgr, static_cast<int>(tensorVarIndex(p, TensorVarGroup::TmpA)));
      DdNode *v_tb = Cudd_bddIthVar(
          mgr, static_cast<int>(tensorVarIndex(p, TensorVarGroup::TmpB)));

      DdNode *eq_left = bddXnor(mgr, v_ap, v_a);
      DdNode *tmp = bddAnd(mgr, id, eq_left);
      Cudd_RecursiveDeref(mgr, eq_left);
      Cudd_RecursiveDeref(mgr, id);
      id = tmp;

      DdNode *eq_right = bddXnor(mgr, v_b, v_bp);
      tmp = bddAnd(mgr, id, eq_right);
      Cudd_RecursiveDeref(mgr, eq_right);
      Cudd_RecursiveDeref(mgr, id);
      id = tmp;

      DdNode *eq_ro = bddXnor(mgr, v_ap, v_b);
      tmp = bddAnd(mgr, ro_eq, eq_ro);
      Cudd_RecursiveDeref(mgr, eq_ro);
      Cudd_RecursiveDeref(mgr, ro_eq);
      ro_eq = tmp;

      tmpVars.push_back(v_ta);
      tmpVars.push_back(v_tb);
      roVars.push_back(v_ap);
      roVars.push_back(v_b);
    }

    state.tensor_one_bdd = id;
    state.tensor_readout_eq = ro_eq;
    state.tensor_tmp_cube = withRef(mgr, [&] {
      return Cudd_bddComputeCube(mgr, tmpVars.data(), phase.data(),
                                 static_cast<int>(tmpVars.size()));
    });
    state.tensor_readout_cube = withRef(mgr, [&] {
      return Cudd_bddComputeCube(mgr, roVars.data(), phase.data(),
                                 static_cast<int>(roVars.size()));
    });
  }
  return state.tensor_manager;
}

DdNode *baseVarAt(unsigned predicate_count, BaseVarGroup group, unsigned idx) {
  return Cudd_bddIthVar(getBaseManager(predicate_count),
                        static_cast<int>(baseVarIndex(idx, group)));
}

DdNode *tensorVarAt(unsigned predicate_count, TensorVarGroup group,
                    unsigned idx) {
  return Cudd_bddIthVar(getTensorManager(predicate_count),
                        static_cast<int>(tensorVarIndex(idx, group)));
}

template <class VarFn>
DdNode *cubeForVars(DdManager *manager, unsigned predicate_count,
                    VarFn &&var_fn) {
  std::vector<DdNode *> vars;
  std::vector<int> phase;
  vars.reserve(predicate_count);
  phase.assign(predicate_count, 1);
  for (unsigned i = 0; i < predicate_count; ++i)
    vars.push_back(var_fn(i));
  return withRef(manager, [&] {
    return Cudd_bddComputeCube(manager, vars.data(), phase.data(),
                               static_cast<int>(vars.size()));
  });
}

DdNode *relationIdentityNode(unsigned predicate_count) {
  getBaseManager(predicate_count);
  DdNode *node = managerState(predicate_count).base_one_bdd;
  Cudd_Ref(node);
  return node;
}

DdNode *tensorIdentityNode(unsigned predicate_count) {
  getTensorManager(predicate_count);
  DdNode *node = managerState(predicate_count).tensor_one_bdd;
  Cudd_Ref(node);
  return node;
}

template <typename VisitFn>
void enumerateBitVectors(unsigned width, VisitFn &&visit);
std::vector<int> assignmentVector(unsigned predicate_count);
std::vector<int> tensorAssignmentVector(unsigned predicate_count);
void setAssignment(std::vector<int> &values, unsigned predicate_count,
                   BaseVarGroup group, std::uint64_t bits);
void setTensorAssignment(std::vector<int> &values, unsigned predicate_count,
                         TensorVarGroup group, std::uint64_t bits);
template <typename GroupFn>
DdNode *transitionCubeGeneric(DdManager *manager, unsigned predicate_count,
                              GroupFn &&group_fn);
DdNode *remapBddWithMap(DdManager *src_manager, DdManager *dst_manager,
                        DdNode *node, const int *index_map);
template <typename MapperFn>
DdNode *remapBddBetweenManagers(DdManager *src_manager, DdManager *dst_manager,
                                DdNode *node, unsigned src_var_count,
                                MapperFn &&mapper);

template <typename GroupEnum>
std::vector<DdNode *> varsForGroupRange(unsigned predicate_count,
                                        GroupEnum group, unsigned begin,
                                        unsigned end);
DdNode *baseGroupCube(unsigned predicate_count,
                      const std::vector<BaseVarGroup> &groups,
                      unsigned begin = 0, unsigned end = 0);
DdNode *tensorGroupCube(unsigned predicate_count,
                        const std::vector<TensorVarGroup> &groups,
                        unsigned begin = 0, unsigned end = 0);
DdNode *tensorEqualityNode(unsigned predicate_count, TensorVarGroup lhs,
                           TensorVarGroup rhs, unsigned begin = 0,
                           unsigned end = 0);
template <typename GroupEnum>
DdNode *
swapVariableGroups(DdManager *manager, DdNode *node, unsigned predicate_count,
                   const std::vector<std::pair<GroupEnum, GroupEnum>> &pairs);
DdNode *remapBaseBddToTensor(DdNode *node, unsigned predicate_count,
                             BaseVarGroup next_group, BaseVarGroup cur_group,
                             TensorVarGroup mapped_next,
                             TensorVarGroup mapped_cur);
DdNode *remapTensorBddToBase(DdNode *node, unsigned predicate_count,
                             TensorVarGroup mapped_cur,
                             TensorVarGroup mapped_next);

DdNode *baseComposeNode(unsigned predicate_count, DdNode *outer,
                        DdNode *inner) {
  DdManager *manager = getBaseManager(predicate_count);
  ManagerState &state = managerState(predicate_count);
  DdNode *zero_node = logicZero(manager);
  if (outer == zero_node || inner == zero_node) {
    Cudd_Ref(zero_node);
    return zero_node;
  }
  if (outer == state.base_one_bdd) {
    Cudd_Ref(inner);
    return inner;
  }
  if (inner == state.base_one_bdd) {
    Cudd_Ref(outer);
    return outer;
  }
  DdNode *outer_mid = remapBddWithMap(
      manager, manager, outer, state.perm_next_to_mid.data());
  DdNode *inner_mid = remapBddWithMap(
      manager, manager, inner, state.perm_cur_to_mid.data());
  DdNode *joined = bddAnd(manager, outer_mid, inner_mid);
  DdNode *result = withRef(manager, [&] {
    return Cudd_bddExistAbstract(manager, joined, state.base_mid_cube);
  });
  Cudd_RecursiveDeref(manager, outer_mid);
  Cudd_RecursiveDeref(manager, inner_mid);
  Cudd_RecursiveDeref(manager, joined);
  return result;
}

DdNode *tensorComposeNode(unsigned predicate_count, DdNode *outer,
                          DdNode *inner) {
  DdManager *manager = getTensorManager(predicate_count);
  ManagerState &state = managerState(predicate_count);
  DdNode *zero_node = logicZero(manager);
  if (outer == zero_node || inner == zero_node) {
    Cudd_Ref(zero_node);
    return zero_node;
  }
  if (outer == state.tensor_one_bdd) {
    Cudd_Ref(inner);
    return inner;
  }
  if (inner == state.tensor_one_bdd) {
    Cudd_Ref(outer);
    return outer;
  }
  DdNode *outer_tmp = remapBddWithMap(
      manager, manager, outer, state.perm_tensor_outer_to_tmp.data());
  DdNode *inner_tmp = remapBddWithMap(
      manager, manager, inner, state.perm_tensor_inner_to_tmp.data());
  DdNode *joined = bddAnd(manager, outer_tmp, inner_tmp);
  DdNode *result = withRef(manager, [&] {
    return Cudd_bddExistAbstract(manager, joined, state.tensor_tmp_cube);
  });
  Cudd_RecursiveDeref(manager, outer_tmp);
  Cudd_RecursiveDeref(manager, inner_tmp);
  Cudd_RecursiveDeref(manager, joined);
  return result;
}

template <typename VisitFn>
void enumerateBitVectors(unsigned width, VisitFn &&visit) {
  assert(width < 64 && "bit-vector enumeration width must be < 64");
  const std::uint64_t total = (std::uint64_t{1} << width);
  if (width == 0) {
    visit(std::uint64_t{0});
    return;
  }
  for (std::uint64_t value = 0; value < total; ++value)
    visit(value);
}

std::vector<int> assignmentVector(unsigned predicate_count) {
  return std::vector<int>(baseTotalVars(predicate_count), 0);
}

std::vector<int> tensorAssignmentVector(unsigned predicate_count) {
  return std::vector<int>(tensorTotalVars(predicate_count), 0);
}

void setAssignment(std::vector<int> &values, unsigned predicate_count,
                   BaseVarGroup group, std::uint64_t bits) {
  for (unsigned i = 0; i < predicate_count; ++i)
    values[baseVarIndex(i, group)] = (bits >> i) & 1U;
}

void setTensorAssignment(std::vector<int> &values, unsigned predicate_count,
                         TensorVarGroup group, std::uint64_t bits) {
  for (unsigned i = 0; i < predicate_count; ++i)
    values[tensorVarIndex(i, group)] = (bits >> i) & 1U;
}

template <typename GroupFn>
DdNode *transitionCubeGeneric(DdManager *manager, unsigned predicate_count,
                              GroupFn &&group_fn) {
  DdNode *node = logicOne(manager);
  Cudd_Ref(node);
  for (unsigned i = 0; i < predicate_count; ++i) {
    const auto lits = group_fn(i);
    for (const auto &lit : lits) {
      DdNode *var = nullptr;
      if (lit.second == 0 || lit.second == 1) {
        var = lit.second ? lit.first : Cudd_Not(lit.first);
      } else {
        continue;
      }
      DdNode *lit_ref = withRef(manager, [&] { return var; });
      DdNode *tmp = bddAnd(manager, node, lit_ref);
      Cudd_RecursiveDeref(manager, lit_ref);
      Cudd_RecursiveDeref(manager, node);
      node = tmp;
    }
  }
  return node;
}

template <typename GroupEnum>
std::vector<DdNode *> varsForGroupRange(unsigned predicate_count,
                                        GroupEnum group, unsigned begin,
                                        unsigned end) {
  if (end == 0 || end > predicate_count)
    end = predicate_count;
  std::vector<DdNode *> vars;
  vars.reserve(end - begin);
  for (unsigned i = begin; i < end; ++i) {
    if (std::is_same<GroupEnum, BaseVarGroup>::value)
      vars.push_back(
          baseVarAt(predicate_count, static_cast<BaseVarGroup>(group), i));
    else
      vars.push_back(
          tensorVarAt(predicate_count, static_cast<TensorVarGroup>(group), i));
  }
  return vars;
}

DdNode *baseGroupCube(unsigned predicate_count,
                      const std::vector<BaseVarGroup> &groups, unsigned begin,
                      unsigned end) {
  DdManager *manager = getBaseManager(predicate_count);
  if (end == 0 || end > predicate_count)
    end = predicate_count;
  std::vector<DdNode *> vars;
  std::vector<int> phase;
  vars.reserve(groups.size() * (end - begin));
  phase.reserve(groups.size() * (end - begin));
  for (BaseVarGroup group : groups) {
    for (unsigned i = begin; i < end; ++i) {
      vars.push_back(baseVarAt(predicate_count, group, i));
      phase.push_back(1);
    }
  }
  return withRef(manager, [&] {
    return Cudd_bddComputeCube(manager, vars.data(), phase.data(),
                               static_cast<int>(vars.size()));
  });
}

DdNode *baseGroupCubeForIndices(unsigned predicate_count,
                                const std::vector<BaseVarGroup> &groups,
                                const std::vector<unsigned> &indices) {
  DdManager *manager = getBaseManager(predicate_count);
  std::vector<DdNode *> vars;
  std::vector<int> phase;
  vars.reserve(groups.size() * indices.size());
  phase.reserve(groups.size() * indices.size());
  for (BaseVarGroup group : groups) {
    for (unsigned idx : indices) {
      vars.push_back(baseVarAt(predicate_count, group, idx));
      phase.push_back(1);
    }
  }
  return withRef(manager, [&] {
    return Cudd_bddComputeCube(manager, vars.data(), phase.data(),
                               static_cast<int>(vars.size()));
  });
}

DdNode *tensorGroupCube(unsigned predicate_count,
                        const std::vector<TensorVarGroup> &groups,
                        unsigned begin, unsigned end) {
  DdManager *manager = getTensorManager(predicate_count);
  if (end == 0 || end > predicate_count)
    end = predicate_count;
  std::vector<DdNode *> vars;
  std::vector<int> phase;
  vars.reserve(groups.size() * (end - begin));
  phase.reserve(groups.size() * (end - begin));
  for (TensorVarGroup group : groups) {
    for (unsigned i = begin; i < end; ++i) {
      vars.push_back(tensorVarAt(predicate_count, group, i));
      phase.push_back(1);
    }
  }
  return withRef(manager, [&] {
    return Cudd_bddComputeCube(manager, vars.data(), phase.data(),
                               static_cast<int>(vars.size()));
  });
}

DdNode *tensorGroupCubeForIndices(unsigned predicate_count,
                                  const std::vector<TensorVarGroup> &groups,
                                  const std::vector<unsigned> &indices) {
  DdManager *manager = getTensorManager(predicate_count);
  std::vector<DdNode *> vars;
  std::vector<int> phase;
  vars.reserve(groups.size() * indices.size());
  phase.reserve(groups.size() * indices.size());
  for (TensorVarGroup group : groups) {
    for (unsigned idx : indices) {
      vars.push_back(tensorVarAt(predicate_count, group, idx));
      phase.push_back(1);
    }
  }
  return withRef(manager, [&] {
    return Cudd_bddComputeCube(manager, vars.data(), phase.data(),
                               static_cast<int>(vars.size()));
  });
}

DdNode *baseEqualityNodeForIndices(unsigned predicate_count, BaseVarGroup lhs,
                                   BaseVarGroup rhs,
                                   const std::vector<unsigned> &indices) {
  DdManager *manager = getBaseManager(predicate_count);
  DdNode *node = logicOne(manager);
  Cudd_Ref(node);
  for (unsigned idx : indices) {
    DdNode *eq = bddXnor(manager, baseVarAt(predicate_count, lhs, idx),
                         baseVarAt(predicate_count, rhs, idx));
    DdNode *tmp = bddAnd(manager, node, eq);
    Cudd_RecursiveDeref(manager, eq);
    Cudd_RecursiveDeref(manager, node);
    node = tmp;
  }
  return node;
}

DdNode *tensorEqualityNode(unsigned predicate_count, TensorVarGroup lhs,
                           TensorVarGroup rhs, unsigned begin, unsigned end) {
  DdManager *manager = getTensorManager(predicate_count);
  if (end == 0 || end > predicate_count)
    end = predicate_count;
  DdNode *node = logicOne(manager);
  Cudd_Ref(node);
  for (unsigned i = begin; i < end; ++i) {
    DdNode *eq = bddXnor(manager, tensorVarAt(predicate_count, lhs, i),
                         tensorVarAt(predicate_count, rhs, i));
    DdNode *tmp = bddAnd(manager, node, eq);
    Cudd_RecursiveDeref(manager, eq);
    Cudd_RecursiveDeref(manager, node);
    node = tmp;
  }
  return node;
}

DdNode *tensorEqualityNodeForIndices(unsigned predicate_count,
                                     TensorVarGroup lhs, TensorVarGroup rhs,
                                     const std::vector<unsigned> &indices) {
  DdManager *manager = getTensorManager(predicate_count);
  DdNode *node = logicOne(manager);
  Cudd_Ref(node);
  for (unsigned idx : indices) {
    DdNode *eq = bddXnor(manager, tensorVarAt(predicate_count, lhs, idx),
                         tensorVarAt(predicate_count, rhs, idx));
    DdNode *tmp = bddAnd(manager, node, eq);
    Cudd_RecursiveDeref(manager, eq);
    Cudd_RecursiveDeref(manager, node);
    node = tmp;
  }
  return node;
}

template <typename GroupEnum>
DdNode *
swapVariableGroups(DdManager *manager, DdNode *node, unsigned predicate_count,
                   const std::vector<std::pair<GroupEnum, GroupEnum>> &pairs) {
  std::vector<int> permutation(
      static_cast<std::size_t>(Cudd_ReadSize(manager)));
  for (int i = 0; i < Cudd_ReadSize(manager); ++i)
    permutation[static_cast<std::size_t>(i)] = i;
  for (const auto &pair : pairs) {
    for (unsigned i = 0; i < predicate_count; ++i) {
      int lhs = 0;
      int rhs = 0;
      if (std::is_same<GroupEnum, BaseVarGroup>::value) {
        lhs = static_cast<int>(
            baseVarIndex(i, static_cast<BaseVarGroup>(pair.first)));
        rhs = static_cast<int>(
            baseVarIndex(i, static_cast<BaseVarGroup>(pair.second)));
      } else {
        lhs = static_cast<int>(
            tensorVarIndex(i, static_cast<TensorVarGroup>(pair.first)));
        rhs = static_cast<int>(
            tensorVarIndex(i, static_cast<TensorVarGroup>(pair.second)));
      }
      std::swap(permutation[static_cast<std::size_t>(lhs)],
                permutation[static_cast<std::size_t>(rhs)]);
    }
  }
  return remapBddWithMap(manager, manager, node, permutation.data());
}

DdNode *remapBddRecursive(DdManager *src_manager, DdManager *dst_manager,
                          DdNode *node, const int *index_map,
                          llvm::SmallDenseMap<DdNode *, DdNode *, 64> &memo) {
  const bool complemented = Cudd_IsComplement(node);
  DdNode *regular = Cudd_Regular(node);
  if (Cudd_IsConstant(regular)) {
    DdNode *base = regular == Cudd_ReadOne(src_manager)
                       ? logicOne(dst_manager)
                       : logicZero(dst_manager);
    DdNode *out = complemented ? Cudd_Not(base) : base;
    Cudd_Ref(out);
    return out;
  }

  auto it = memo.find(regular);
  if (it != memo.end()) {
    DdNode *out = complemented ? Cudd_Not(it->second) : it->second;
    Cudd_Ref(out);
    return out;
  }

  const unsigned src_index = Cudd_NodeReadIndex(regular);
  const int dst_index = index_map[src_index];
  assert(dst_index >= 0);
  DdNode *var = Cudd_bddIthVar(dst_manager, dst_index);
  DdNode *then_branch = remapBddRecursive(src_manager, dst_manager,
                                          Cudd_T(regular), index_map, memo);
  DdNode *else_branch = remapBddRecursive(src_manager, dst_manager,
                                          Cudd_E(regular), index_map, memo);
  DdNode *rebuilt = withRef(dst_manager, [&] {
    return Cudd_bddIte(dst_manager, var, then_branch, else_branch);
  });
  Cudd_RecursiveDeref(dst_manager, then_branch);
  Cudd_RecursiveDeref(dst_manager, else_branch);
  memo.insert(std::make_pair(regular, rebuilt));

  DdNode *out = complemented ? Cudd_Not(rebuilt) : rebuilt;
  Cudd_Ref(out);
  return out;
}

DdNode *remapBddWithMap(DdManager *src_manager, DdManager *dst_manager,
                        DdNode *node, const int *index_map) {
  llvm::SmallDenseMap<DdNode *, DdNode *, 64> memo;
  DdNode *result =
      remapBddRecursive(src_manager, dst_manager, node, index_map, memo);
  for (const auto &entry : memo)
    Cudd_RecursiveDeref(dst_manager, entry.second);
  return result;
}

template <typename MapperFn>
DdNode *remapBddBetweenManagers(DdManager *src_manager, DdManager *dst_manager,
                                DdNode *node, unsigned src_var_count,
                                MapperFn &&mapper) {
  std::vector<int> index_map(src_var_count, -1);
  for (unsigned i = 0; i < src_var_count; ++i)
    index_map[i] = mapper(i);
  return remapBddWithMap(src_manager, dst_manager, node, index_map.data());
}

DdNode *remapBaseBddToTensor(DdNode *node, unsigned predicate_count,
                             BaseVarGroup next_group, BaseVarGroup cur_group,
                             TensorVarGroup mapped_next,
                             TensorVarGroup mapped_cur) {
  return remapBddBetweenManagers(
      getBaseManager(predicate_count), getTensorManager(predicate_count), node,
      baseTotalVars(predicate_count), [&](unsigned src_index) {
        const unsigned predicate = src_index / 3;
        const unsigned group = src_index % 3;
        if (group == static_cast<unsigned>(next_group))
          return static_cast<int>(tensorVarIndex(predicate, mapped_next));
        if (group == static_cast<unsigned>(cur_group))
          return static_cast<int>(tensorVarIndex(predicate, mapped_cur));
        return -1;
      });
}

DdNode *remapTensorBddToBase(DdNode *node, unsigned predicate_count,
                             TensorVarGroup mapped_cur,
                             TensorVarGroup mapped_next) {
  return remapBddBetweenManagers(
      getTensorManager(predicate_count), getBaseManager(predicate_count), node,
      tensorTotalVars(predicate_count), [&](unsigned src_index) {
        const unsigned predicate = src_index / 6;
        const unsigned group = src_index % 6;
        if (group == static_cast<unsigned>(mapped_cur))
          return static_cast<int>(baseVarIndex(predicate, BaseVarGroup::Cur));
        if (group == static_cast<unsigned>(mapped_next))
          return static_cast<int>(baseVarIndex(predicate, BaseVarGroup::Next));
        return -1;
      });
}

std::shared_ptr<PredicateRelation::Impl>
makeRelationImpl(unsigned predicate_count, DdNode *node) {
  return std::make_shared<PredicateRelation::Impl>(predicate_count, node);
}

std::shared_ptr<PredicateTensorRelation::Impl>
makeTensorImpl(unsigned predicate_count, DdNode *node) {
  return std::make_shared<PredicateTensorRelation::Impl>(predicate_count, node);
}

PredicateRelation relationFromNode(unsigned predicate_count, DdNode *node) {
  return PredicateRelation(makeRelationImpl(predicate_count, node));
}

PredicateTensorRelation tensorFromNode(unsigned predicate_count, DdNode *node) {
  return PredicateTensorRelation(makeTensorImpl(predicate_count, node));
}

const std::shared_ptr<PredicateRelation::Impl> &
implOf(const PredicateRelation &value) {
  return value.impl;
}

const std::shared_ptr<PredicateTensorRelation::Impl> &
implOf(const PredicateTensorRelation &value) {
  return value.impl;
}

DdNode *formulaNode(const PredicateFormula &formula, unsigned predicate_count) {
  const auto &impl = formula.impl;
  assert(impl && "PredicateFormula must have an implementation");
  DdManager *manager = getBaseManager(predicate_count);
  switch (impl->kind) {
  case PredicateFormula::Impl::Kind::Constant: {
    DdNode *node = impl->bool_value ? logicOne(manager) : logicZero(manager);
    Cudd_Ref(node);
    return node;
  }
  case PredicateFormula::Impl::Kind::Variable: {
    assert(impl->predicate < predicate_count);
    DdNode *node = baseVarAt(predicate_count,
                            impl->version == PredicateVariableVersion::Current
                                ? BaseVarGroup::Cur
                                : BaseVarGroup::Next,
                            impl->predicate);
    Cudd_Ref(node);
    return node;
  }
  case PredicateFormula::Impl::Kind::Not: {
    DdNode *operand = formulaNode(PredicateFormula(impl->lhs), predicate_count);
    DdNode *node = withRef(manager, [&] { return Cudd_Not(operand); });
    Cudd_RecursiveDeref(manager, operand);
    return node;
  }
  case PredicateFormula::Impl::Kind::And:
  case PredicateFormula::Impl::Kind::Or:
  case PredicateFormula::Impl::Kind::Xor:
  case PredicateFormula::Impl::Kind::Implies:
  case PredicateFormula::Impl::Kind::Eq:
  case PredicateFormula::Impl::Kind::Neq: {
    DdNode *lhs = formulaNode(PredicateFormula(impl->lhs), predicate_count);
    DdNode *rhs = formulaNode(PredicateFormula(impl->rhs), predicate_count);
    DdNode *node = nullptr;
    switch (impl->kind) {
    case PredicateFormula::Impl::Kind::And:
      node = bddAnd(manager, lhs, rhs);
      break;
    case PredicateFormula::Impl::Kind::Or:
      node = bddOr(manager, lhs, rhs);
      break;
    case PredicateFormula::Impl::Kind::Xor:
      node = withRef(manager, [&] { return Cudd_bddXor(manager, lhs, rhs); });
      break;
    case PredicateFormula::Impl::Kind::Implies: {
      DdNode *not_lhs = withRef(manager, [&] { return Cudd_Not(lhs); });
      node = bddOr(manager, not_lhs, rhs);
      Cudd_RecursiveDeref(manager, not_lhs);
      break;
    }
    case PredicateFormula::Impl::Kind::Eq:
      node = bddXnor(manager, lhs, rhs);
      break;
    case PredicateFormula::Impl::Kind::Neq: {
      DdNode *eq = bddXnor(manager, lhs, rhs);
      node = withRef(manager, [&] { return Cudd_Not(eq); });
      Cudd_RecursiveDeref(manager, eq);
      break;
    }
    default:
      break;
    }
    Cudd_RecursiveDeref(manager, lhs);
    Cudd_RecursiveDeref(manager, rhs);
    return node;
  }
  case PredicateFormula::Impl::Kind::Ite: {
    DdNode *cond = formulaNode(PredicateFormula(impl->lhs), predicate_count);
    DdNode *then_node = formulaNode(PredicateFormula(impl->rhs), predicate_count);
    DdNode *else_node =
        formulaNode(PredicateFormula(impl->extra), predicate_count);
    DdNode *node = withRef(
        manager, [&] { return Cudd_bddIte(manager, cond, then_node, else_node); });
    Cudd_RecursiveDeref(manager, cond);
    Cudd_RecursiveDeref(manager, then_node);
    Cudd_RecursiveDeref(manager, else_node);
    return node;
  }
  }

  assert(false && "unsupported predicate formula kind");
  DdNode *node = logicZero(manager);
  Cudd_Ref(node);
  return node;
}

PredicateRelation relationFromTransitionsImpl(
    unsigned predicate_count,
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> &transitions) {
  DdManager *manager = getBaseManager(predicate_count);
  DdNode *result = logicZero(manager);
  Cudd_Ref(result);
  for (const auto &transition : transitions) {
    DdNode *cube =
        transitionCubeGeneric(manager, predicate_count, [&](unsigned idx) {
          return std::array<std::pair<DdNode *, int>, 2>{
              std::make_pair(baseVarAt(predicate_count, BaseVarGroup::Cur, idx),
                             static_cast<int>((transition.first >> idx) & 1U)),
              std::make_pair(
                  baseVarAt(predicate_count, BaseVarGroup::Next, idx),
                  static_cast<int>((transition.second >> idx) & 1U))};
        });
    DdNode *merged = bddOr(manager, result, cube);
    Cudd_RecursiveDeref(manager, cube);
    Cudd_RecursiveDeref(manager, result);
    result = merged;
  }
  return relationFromNode(predicate_count, result);
}

PredicateTensorRelation tensorFromTransitionsImpl(
    unsigned predicate_count,
    const std::vector<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t,
                                 std::uint64_t>> &transitions) {
  DdManager *manager = getTensorManager(predicate_count);
  DdNode *result = logicZero(manager);
  Cudd_Ref(result);
  for (const auto &transition : transitions) {
    DdNode *cube =
        transitionCubeGeneric(manager, predicate_count, [&](unsigned idx) {
          return std::array<std::pair<DdNode *, int>, 4>{
              std::make_pair(
                  tensorVarAt(predicate_count, TensorVarGroup::APrime, idx),
                  static_cast<int>((std::get<0>(transition) >> idx) & 1U)),
              std::make_pair(
                  tensorVarAt(predicate_count, TensorVarGroup::B, idx),
                  static_cast<int>((std::get<1>(transition) >> idx) & 1U)),
              std::make_pair(
                  tensorVarAt(predicate_count, TensorVarGroup::A, idx),
                  static_cast<int>((std::get<2>(transition) >> idx) & 1U)),
              std::make_pair(
                  tensorVarAt(predicate_count, TensorVarGroup::BPrime, idx),
                  static_cast<int>((std::get<3>(transition) >> idx) & 1U))};
        });
    DdNode *merged = bddOr(manager, result, cube);
    Cudd_RecursiveDeref(manager, cube);
    Cudd_RecursiveDeref(manager, result);
    result = merged;
  }
  return tensorFromNode(predicate_count, result);
}

std::vector<std::pair<std::uint64_t, std::uint64_t>>
materializeRelationImpl(const PredicateRelation &relation) {
  const unsigned predicate_count = implOf(relation)->predicate_count;
  assert(predicate_count <= 63 &&
         "materialize() supports at most 63 predicates");
  if (predicate_count > kMaxMaterializePredicatesRelation) {
    throw std::runtime_error(
        "materialize() refused: exact enumeration is infeasible for this "
        "predicate count");
  }
  DdManager *manager = getBaseManager(predicate_count);
  std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
  std::vector<int> values = assignmentVector(predicate_count);
  enumerateBitVectors(predicate_count, [&](std::uint64_t cur_bits) {
    enumerateBitVectors(predicate_count, [&](std::uint64_t next_bits) {
      std::fill(values.begin(), values.end(), 0);
      setAssignment(values, predicate_count, BaseVarGroup::Cur, cur_bits);
      setAssignment(values, predicate_count, BaseVarGroup::Next, next_bits);
      if (Cudd_Eval(manager, implOf(relation)->bdd, values.data()) !=
          logicZero(manager)) {
        out.emplace_back(cur_bits, next_bits);
      }
    });
  });
  return out;
}

std::vector<
    std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>>
materializeTensorImpl(const PredicateTensorRelation &relation) {
  const unsigned predicate_count = implOf(relation)->predicate_count;
  assert(predicate_count <= 63 &&
         "tensor materialization supports at most 63 predicates");
  if (predicate_count > kMaxMaterializePredicatesTensor) {
    throw std::runtime_error(
        "tensor materialize() refused: exact enumeration is infeasible for "
        "this predicate count");
  }
  DdManager *manager = getTensorManager(predicate_count);
  std::vector<
      std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>>
      out;
  std::vector<int> values = tensorAssignmentVector(predicate_count);
  enumerateBitVectors(predicate_count, [&](std::uint64_t a_prime) {
    enumerateBitVectors(predicate_count, [&](std::uint64_t b) {
      enumerateBitVectors(predicate_count, [&](std::uint64_t a) {
        enumerateBitVectors(predicate_count, [&](std::uint64_t b_prime) {
          std::fill(values.begin(), values.end(), 0);
          setTensorAssignment(values, predicate_count, TensorVarGroup::APrime,
                              a_prime);
          setTensorAssignment(values, predicate_count, TensorVarGroup::B, b);
          setTensorAssignment(values, predicate_count, TensorVarGroup::A, a);
          setTensorAssignment(values, predicate_count, TensorVarGroup::BPrime,
                              b_prime);
          if (Cudd_Eval(manager, implOf(relation)->bdd, values.data()) !=
              logicZero(manager)) {
            out.emplace_back(a_prime, b, a, b_prime);
          }
        });
      });
    });
  });
  return out;
}

PredicateRelation transposeRelationImpl(const PredicateRelation &relation) {
  const unsigned predicate_count = implOf(relation)->predicate_count;
  DdManager *manager = getBaseManager(predicate_count);
  ManagerState &state = managerState(predicate_count);
  return relationFromNode(
      predicate_count,
      remapBddWithMap(manager, manager, implOf(relation)->bdd,
                      state.perm_cur_next_swap.data()));
}

PredicateTensorRelation coupleRelationImpl(const PredicateRelation &lhs,
                                           const PredicateRelation &rhs) {
  const unsigned predicate_count = implOf(lhs)->predicate_count;
  assert(predicate_count == implOf(rhs)->predicate_count);
  DdManager *manager = getTensorManager(predicate_count);
  DdNode *base_zero = logicZero(getBaseManager(predicate_count));
  if (implOf(lhs)->bdd == base_zero || implOf(rhs)->bdd == base_zero) {
    DdNode *tz = logicZero(manager);
    Cudd_Ref(tz);
    return tensorFromNode(predicate_count, tz);
  }
  DdNode *lhs_tensor = remapBaseBddToTensor(
      implOf(lhs)->bdd, predicate_count, BaseVarGroup::Next, BaseVarGroup::Cur,
      TensorVarGroup::APrime, TensorVarGroup::A);
  DdNode *rhs_tensor = remapBaseBddToTensor(
      implOf(rhs)->bdd, predicate_count, BaseVarGroup::Next, BaseVarGroup::Cur,
      TensorVarGroup::BPrime, TensorVarGroup::B);
  DdNode *coupled = bddAnd(manager, lhs_tensor, rhs_tensor);
  Cudd_RecursiveDeref(manager, lhs_tensor);
  Cudd_RecursiveDeref(manager, rhs_tensor);
  return tensorFromNode(predicate_count, coupled);
}

PredicateRelation readoutTensorImpl(const PredicateTensorRelation &relation) {
  const unsigned predicate_count = implOf(relation)->predicate_count;
  DdManager *manager = getTensorManager(predicate_count);
  ManagerState &state = managerState(predicate_count);
  if (implOf(relation)->bdd == logicZero(manager)) {
    DdNode *bz = logicZero(getBaseManager(predicate_count));
    Cudd_Ref(bz);
    return relationFromNode(predicate_count, bz);
  }
  if (implOf(relation)->bdd == state.tensor_one_bdd)
    return PredicateRelationDomain::one();
  DdNode *restricted = bddAnd(manager, implOf(relation)->bdd,
                            state.tensor_readout_eq);
  DdNode *abstracted = withRef(manager, [&] {
    return Cudd_bddExistAbstract(manager, restricted,
                                 state.tensor_readout_cube);
  });
  Cudd_RecursiveDeref(manager, restricted);
  DdNode *base = remapTensorBddToBase(
      abstracted, predicate_count, TensorVarGroup::A, TensorVarGroup::BPrime);
  Cudd_RecursiveDeref(manager, abstracted);
  return relationFromNode(predicate_count, base);
}

std::vector<unsigned> localPredicateIndices(unsigned predicate_count) {
  std::vector<unsigned> indices;
  const auto &mask = activeLocalPredicateMask();
  indices.reserve(activeLocalPredicateCount());
  for (unsigned predicate = 0; predicate < predicate_count; ++predicate) {
    if (mask[predicate])
      indices.push_back(predicate);
  }
  return indices;
}

PredicateRelation projectRelationImpl(const PredicateRelation &relation) {
  const unsigned predicate_count = implOf(relation)->predicate_count;
  const unsigned local_count = activeLocalPredicateCount();
  if (local_count == 0)
    return relation;
  DdManager *manager = getBaseManager(predicate_count);
  ManagerState &state = managerState(predicate_count);
  if (implOf(relation)->bdd == logicZero(manager) ||
      implOf(relation)->bdd == state.base_one_bdd)
    return relation;

  const std::uint64_t epoch =
      configurationEpochRef().load(std::memory_order_acquire);
  if (state.cached_local_base_epoch != epoch) {
    const auto local_indices = localPredicateIndices(predicate_count);
    if (state.cached_base_local_cube)
      Cudd_RecursiveDeref(manager, state.cached_base_local_cube);
    if (state.cached_base_local_eq)
      Cudd_RecursiveDeref(manager, state.cached_base_local_eq);
    state.cached_base_local_cube = baseGroupCubeForIndices(
        predicate_count, {BaseVarGroup::Cur, BaseVarGroup::Next},
        local_indices);
    state.cached_base_local_eq = baseEqualityNodeForIndices(
        predicate_count, BaseVarGroup::Cur, BaseVarGroup::Next, local_indices);
    state.cached_local_base_epoch = epoch;
  }

  DdNode *abstracted = withRef(manager, [&] {
    return Cudd_bddExistAbstract(manager, implOf(relation)->bdd,
                                 state.cached_base_local_cube);
  });
  DdNode *projected = bddAnd(manager, abstracted, state.cached_base_local_eq);
  Cudd_RecursiveDeref(manager, abstracted);
  return relationFromNode(predicate_count, projected);
}

PredicateRelation formulaRelationImpl(const PredicateFormula &formula) {
  return relationFromNode(activePredicateCount(),
                          formulaNode(formula, activePredicateCount()));
}

PredicateRelation guardRelationImpl(const PredicateFormula &formula) {
  const unsigned predicate_count = activePredicateCount();
  DdManager *manager = getBaseManager(predicate_count);
  DdNode *node = relationIdentityNode(predicate_count);
  DdNode *guard = formulaNode(formula, predicate_count);
  DdNode *result = bddAnd(manager, node, guard);
  Cudd_RecursiveDeref(manager, node);
  Cudd_RecursiveDeref(manager, guard);
  return relationFromNode(predicate_count, result);
}

PredicateRelation parallelAssignImpl(
    const std::vector<PredicateUpdate> &updates,
    const std::optional<PredicateFormula> &constraint) {
  const unsigned predicate_count = activePredicateCount();
  DdManager *manager = getBaseManager(predicate_count);

  std::vector<bool> assigned(predicate_count, false);
  std::vector<std::optional<PredicateFormula>> can_be_false(predicate_count);
  std::vector<std::optional<PredicateFormula>> can_be_true(predicate_count);
  for (const auto &update : updates) {
    assert(update.predicate < predicate_count);
    assigned[update.predicate] = true;
    can_be_false[update.predicate] = update.can_be_false;
    can_be_true[update.predicate] = update.can_be_true;
  }

  DdNode *node = logicOne(manager);
  Cudd_Ref(node);
  for (unsigned predicate = 0; predicate < predicate_count; ++predicate) {
    DdNode *constraint_node = nullptr;
    if (assigned[predicate]) {
      DdNode *true_case = nullptr;
      DdNode *false_case = nullptr;
      if (can_be_true[predicate].has_value()) {
        DdNode *rhs_true = formulaNode(*can_be_true[predicate], predicate_count);
        true_case = bddAnd(manager,
                           baseVarAt(predicate_count, BaseVarGroup::Next, predicate),
                           rhs_true);
        Cudd_RecursiveDeref(manager, rhs_true);
      }
      if (can_be_false[predicate].has_value()) {
        DdNode *rhs_false =
            formulaNode(*can_be_false[predicate], predicate_count);
        false_case = bddAnd(
            manager,
            Cudd_Not(baseVarAt(predicate_count, BaseVarGroup::Next, predicate)),
            rhs_false);
        Cudd_RecursiveDeref(manager, rhs_false);
      }
      if (true_case && false_case) {
        constraint_node = bddOr(manager, true_case, false_case);
        Cudd_RecursiveDeref(manager, true_case);
        Cudd_RecursiveDeref(manager, false_case);
      } else if (true_case) {
        constraint_node = true_case;
      } else if (false_case) {
        constraint_node = false_case;
      } else {
        continue;
      }
    } else if (!assigned[predicate]) {
      constraint_node =
          bddXnor(manager, baseVarAt(predicate_count, BaseVarGroup::Cur, predicate),
                  baseVarAt(predicate_count, BaseVarGroup::Next, predicate));
    } else {
      continue;
    }
    DdNode *tmp = bddAnd(manager, node, constraint_node);
    Cudd_RecursiveDeref(manager, node);
    Cudd_RecursiveDeref(manager, constraint_node);
    node = tmp;
  }

  if (constraint.has_value()) {
    DdNode *extra = formulaNode(*constraint, predicate_count);
    DdNode *tmp = bddAnd(manager, node, extra);
    Cudd_RecursiveDeref(manager, node);
    Cudd_RecursiveDeref(manager, extra);
    node = tmp;
  }

  return relationFromNode(predicate_count, node);
}

PredicateTensorRelation
projectTensorImpl(const PredicateTensorRelation &relation) {
  const unsigned predicate_count = implOf(relation)->predicate_count;
  const unsigned local_count = activeLocalPredicateCount();
  if (local_count == 0)
    return relation;
  DdManager *manager = getTensorManager(predicate_count);
  ManagerState &state = managerState(predicate_count);
  if (implOf(relation)->bdd == logicZero(manager) ||
      implOf(relation)->bdd == state.tensor_one_bdd)
    return relation;

  const std::uint64_t epoch =
      configurationEpochRef().load(std::memory_order_acquire);
  if (state.cached_local_tensor_epoch != epoch) {
    const auto local_indices = localPredicateIndices(predicate_count);
    if (state.cached_tensor_local_match_in)
      Cudd_RecursiveDeref(manager, state.cached_tensor_local_match_in);
    if (state.cached_tensor_local_cube)
      Cudd_RecursiveDeref(manager, state.cached_tensor_local_cube);
    if (state.cached_tensor_local_eq_out)
      Cudd_RecursiveDeref(manager, state.cached_tensor_local_eq_out);

    state.cached_tensor_local_match_in = tensorEqualityNodeForIndices(
        predicate_count, TensorVarGroup::APrime, TensorVarGroup::B,
        local_indices);
    state.cached_tensor_local_cube = tensorGroupCubeForIndices(
        predicate_count,
        {TensorVarGroup::APrime, TensorVarGroup::B, TensorVarGroup::A,
         TensorVarGroup::BPrime},
        local_indices);
    DdNode *left_eq = tensorEqualityNodeForIndices(
        predicate_count, TensorVarGroup::APrime, TensorVarGroup::A,
        local_indices);
    DdNode *right_eq = tensorEqualityNodeForIndices(
        predicate_count, TensorVarGroup::B, TensorVarGroup::BPrime,
        local_indices);
    state.cached_tensor_local_eq_out = bddAnd(manager, left_eq, right_eq);
    Cudd_RecursiveDeref(manager, left_eq);
    Cudd_RecursiveDeref(manager, right_eq);
    state.cached_local_tensor_epoch = epoch;
  }

  DdNode *restricted = bddAnd(manager, implOf(relation)->bdd,
                            state.cached_tensor_local_match_in);
  DdNode *abstracted = withRef(manager, [&] {
    return Cudd_bddExistAbstract(manager, restricted,
                                 state.cached_tensor_local_cube);
  });
  Cudd_RecursiveDeref(manager, restricted);
  DdNode *projected =
      bddAnd(manager, abstracted, state.cached_tensor_local_eq_out);
  Cudd_RecursiveDeref(manager, abstracted);
  return tensorFromNode(predicate_count, projected);
}

std::string currentPredicateConfigurationKey() {
  const unsigned predicate_count = PredicateRelationDomain::getPredicateCount();
  std::string key = std::to_string(predicate_count) + ":";
  for (unsigned predicate = 0; predicate < predicate_count; ++predicate)
    key.push_back(PredicateRelationDomain::isLocalPredicate(predicate) ? 'L'
                                                                       : 'G');
  return key;
}

std::vector<PredicateRelation> validationBaseSamples() {
  std::vector<PredicateRelation> samples;
  samples.push_back(PredicateRelationDomain::zero());
  samples.push_back(PredicateRelationDomain::one());

  const unsigned predicate_count = PredicateRelationDomain::getPredicateCount();
  for (unsigned predicate = 0; predicate < predicate_count; ++predicate) {
    samples.push_back(PredicateRelationDomain::assume(predicate, false));
    samples.push_back(PredicateRelationDomain::assume(predicate, true));
    samples.push_back(PredicateRelationDomain::assignConst(predicate, false));
    samples.push_back(PredicateRelationDomain::assignConst(predicate, true));
  }
  return samples;
}

std::vector<PredicateTensorRelation>
validationTensorSamples(const std::vector<PredicateRelation> &base_samples) {
  std::vector<PredicateTensorRelation> samples;
  for (const auto &lhs : base_samples)
    for (const auto &rhs : base_samples)
      samples.push_back(PredicateTensorDomain::couple(lhs, rhs));
  return samples;
}

bool validatePredicateTensorCoreLaws(
    const std::vector<PredicateRelation> &base,
    const std::vector<PredicateTensorRelation> &tensor) {
  for (const auto &value : base) {
    if (!PredicateRelationDomain::equal(
            PredicateTensorDomain::readout(
                TensorSemiringTraits<PredicateRelationDomain>::right_constant(
                    value)),
            value)) {
      return false;
    }
    if (!PredicateRelationDomain::equal(
            PredicateTensorDomain::readout(
                TensorSemiringTraits<PredicateRelationDomain>::left_constant(
                    value)),
            value)) {
      return false;
    }
    if (!PredicateRelationDomain::equal(
            PredicateRelationDomain::transpose(
                PredicateRelationDomain::transpose(value)),
            value)) {
      return false;
    }
  }

  for (const auto &lhs : base) {
    for (const auto &rhs : base) {
      if (!PredicateRelationDomain::equal(
              PredicateTensorDomain::readout(
                  PredicateTensorDomain::couple(lhs, rhs)),
              PredicateRelationDomain::extend(lhs, rhs))) {
        return false;
      }
      if (!PredicateRelationDomain::equal(
              PredicateRelationDomain::transpose(
                  PredicateRelationDomain::extend(lhs, rhs)),
              PredicateRelationDomain::extend(
                  PredicateRelationDomain::transpose(rhs),
                  PredicateRelationDomain::transpose(lhs)))) {
        return false;
      }
    }
  }

  for (const auto &lhs : tensor) {
    if (!PredicateTensorDomain::equal(PredicateTensorDomain::projectT(
                                          PredicateTensorDomain::projectT(lhs)),
                                      PredicateTensorDomain::projectT(lhs))) {
      return false;
    }
    for (const auto &rhs : tensor) {
      if (!PredicateRelationDomain::equal(
              PredicateTensorDomain::readout(
                  PredicateTensorDomain::combine(lhs, rhs)),
              PredicateRelationDomain::combine(
                  PredicateTensorDomain::readout(lhs),
                  PredicateTensorDomain::readout(rhs)))) {
        return false;
      }
    }
  }

  for (const auto &a : base) {
    for (const auto &b : base) {
      for (const auto &c : base) {
        for (const auto &d : base) {
          const auto lhs = PredicateTensorDomain::extend(
              PredicateTensorDomain::couple(a, b),
              PredicateTensorDomain::couple(c, d));
          const auto rhs = PredicateTensorDomain::couple(
              PredicateRelationDomain::extend(c, a),
              PredicateRelationDomain::extend(b, d));
          if (!PredicateTensorDomain::equal(lhs, rhs))
            return false;
          if (!PredicateRelationDomain::equal(
                  PredicateTensorDomain::readout(lhs),
                  PredicateRelationDomain::extend(
                      PredicateRelationDomain::extend(c, a),
                      PredicateRelationDomain::extend(b, d)))) {
            return false;
          }
        }
      }
    }
  }

  return true;
}

bool validatePredicateTensorProjectionLaws(
    const std::vector<PredicateRelation> &base,
    const std::vector<PredicateTensorRelation> &tensor) {
  for (const auto &lhs : base) {
    for (const auto &rhs : base) {
      if (!PredicateRelationDomain::equal(
              PredicateRelationDomain::project(
                  PredicateRelationDomain::combine(lhs, rhs)),
              PredicateRelationDomain::combine(
                  PredicateRelationDomain::project(lhs),
                  PredicateRelationDomain::project(rhs)))) {
        return false;
      }
      if (!PredicateRelationDomain::equal(
              PredicateRelationDomain::merge(lhs, rhs),
              PredicateRelationDomain::extend(
                  lhs, PredicateRelationDomain::project(rhs)))) {
        return false;
      }
    }
  }

  for (const auto &lhs : tensor) {
    for (const auto &rhs : tensor) {
      if (!PredicateTensorDomain::equal(
              PredicateTensorDomain::projectT(
                  PredicateTensorDomain::combine(lhs, rhs)),
              PredicateTensorDomain::combine(
                  PredicateTensorDomain::projectT(lhs),
                  PredicateTensorDomain::projectT(rhs)))) {
        return false;
      }
      const auto projected_lhs = PredicateTensorDomain::projectT(lhs);
      const auto projected_rhs = PredicateTensorDomain::projectT(rhs);
      if (!PredicateTensorDomain::equal(
              PredicateTensorDomain::extend(projected_lhs, projected_rhs),
              PredicateTensorDomain::projectT(
                  PredicateTensorDomain::extend(lhs, projected_rhs)))) {
        return false;
      }
      if (!PredicateTensorDomain::equal(
              PredicateTensorDomain::extend(projected_lhs, projected_rhs),
              PredicateTensorDomain::projectT(
                  PredicateTensorDomain::extend(projected_lhs, rhs)))) {
        return false;
      }
      if (!PredicateTensorDomain::equal(
              PredicateTensorDomain::merge(lhs, rhs),
              PredicateTensorDomain::extend(
                  lhs, PredicateTensorDomain::projectT(rhs)))) {
        return false;
      }
    }
  }

  return true;
}

} // namespace

PredicateRelation::Impl::~Impl() {
  if (bdd)
    Cudd_RecursiveDeref(getBaseManager(predicate_count), bdd);
}

PredicateTensorRelation::Impl::~Impl() {
  if (bdd)
    Cudd_RecursiveDeref(getTensorManager(predicate_count), bdd);
}

PredicateRelation::PredicateRelation()
    : impl(makeRelationImpl(
          activePredicateCount(),
          withRef(getBaseManager(activePredicateCount()), [&] {
            return logicZero(getBaseManager(activePredicateCount()));
          }))) {}

PredicateRelation::PredicateRelation(std::shared_ptr<Impl> impl_in)
    : impl(std::move(impl_in)) {}

PredicateRelation::PredicateRelation(const PredicateRelation &) = default;
PredicateRelation::PredicateRelation(PredicateRelation &&) noexcept = default;
PredicateRelation &
PredicateRelation::operator=(const PredicateRelation &) = default;
PredicateRelation &
PredicateRelation::operator=(PredicateRelation &&) noexcept = default;
PredicateRelation::~PredicateRelation() = default;

PredicateFormula::PredicateFormula() = default;
PredicateFormula::PredicateFormula(std::shared_ptr<const Impl> impl_in)
    : impl(std::move(impl_in)) {}
PredicateFormula::PredicateFormula(const PredicateFormula &) = default;
PredicateFormula::PredicateFormula(PredicateFormula &&) noexcept = default;
PredicateFormula &PredicateFormula::operator=(const PredicateFormula &) = default;
PredicateFormula &PredicateFormula::operator=(PredicateFormula &&) noexcept =
    default;
PredicateFormula::~PredicateFormula() = default;

PredicateFormula PredicateFormula::constant(bool value) {
  return PredicateFormula(std::make_shared<Impl>(value));
}

PredicateFormula PredicateFormula::variable(unsigned predicate,
                                            PredicateVariableVersion version) {
  return PredicateFormula(std::make_shared<Impl>(predicate, version));
}

PredicateFormula PredicateFormula::negate(const PredicateFormula &operand) {
  return PredicateFormula(
      std::make_shared<Impl>(Impl::Kind::Not, operand.impl));
}

PredicateFormula PredicateFormula::conjunction(const PredicateFormula &lhs,
                                               const PredicateFormula &rhs) {
  return PredicateFormula(
      std::make_shared<Impl>(Impl::Kind::And, lhs.impl, rhs.impl));
}

PredicateFormula PredicateFormula::disjunction(const PredicateFormula &lhs,
                                               const PredicateFormula &rhs) {
  return PredicateFormula(
      std::make_shared<Impl>(Impl::Kind::Or, lhs.impl, rhs.impl));
}

PredicateFormula PredicateFormula::exclusiveOr(const PredicateFormula &lhs,
                                               const PredicateFormula &rhs) {
  return PredicateFormula(
      std::make_shared<Impl>(Impl::Kind::Xor, lhs.impl, rhs.impl));
}

PredicateFormula PredicateFormula::implication(const PredicateFormula &lhs,
                                               const PredicateFormula &rhs) {
  return PredicateFormula(
      std::make_shared<Impl>(Impl::Kind::Implies, lhs.impl, rhs.impl));
}

PredicateFormula PredicateFormula::equals(const PredicateFormula &lhs,
                                          const PredicateFormula &rhs) {
  return PredicateFormula(
      std::make_shared<Impl>(Impl::Kind::Eq, lhs.impl, rhs.impl));
}

PredicateFormula PredicateFormula::notEquals(const PredicateFormula &lhs,
                                             const PredicateFormula &rhs) {
  return PredicateFormula(
      std::make_shared<Impl>(Impl::Kind::Neq, lhs.impl, rhs.impl));
}

PredicateFormula PredicateFormula::ite(const PredicateFormula &cond,
                                       const PredicateFormula &then_value,
                                       const PredicateFormula &else_value) {
  return PredicateFormula(std::make_shared<Impl>(Impl::Kind::Ite, cond.impl,
                                                 then_value.impl,
                                                 else_value.impl));
}

PredicateTensorRelation::PredicateTensorRelation()
    : impl(makeTensorImpl(
          activePredicateCount(),
          withRef(getTensorManager(activePredicateCount()), [&] {
            return logicZero(getTensorManager(activePredicateCount()));
          }))) {}

PredicateTensorRelation::PredicateTensorRelation(std::shared_ptr<Impl> impl_in)
    : impl(std::move(impl_in)) {}

PredicateTensorRelation::PredicateTensorRelation(
    const PredicateTensorRelation &) = default;
PredicateTensorRelation::PredicateTensorRelation(
    PredicateTensorRelation &&) noexcept = default;
PredicateTensorRelation &
PredicateTensorRelation::operator=(const PredicateTensorRelation &) = default;
PredicateTensorRelation &PredicateTensorRelation::operator=(
    PredicateTensorRelation &&) noexcept = default;
PredicateTensorRelation::~PredicateTensorRelation() = default;

void PredicateRelationDomain::configure(unsigned predicate_count,
                                        unsigned local_predicate_count) {
  assert(predicate_count > 0 &&
         "PredicateRelationDomain::configure requires at least one predicate");
  assert(local_predicate_count <= predicate_count);
  std::vector<unsigned> local_predicates;
  local_predicates.reserve(local_predicate_count);
  for (unsigned predicate = predicate_count - local_predicate_count;
       predicate < predicate_count; ++predicate) {
    local_predicates.push_back(predicate);
  }
  configure(predicate_count, local_predicates);
}

void PredicateRelationDomain::configure(
    unsigned predicate_count, const std::vector<unsigned> &local_predicates) {
  assert(predicate_count > 0 &&
         "PredicateRelationDomain::configure requires at least one predicate");
  configuredPredicateCountRef() = predicate_count;
  configuredLocalPredicateCountRef() =
      static_cast<unsigned>(local_predicates.size());
  auto &mask = configuredLocalPredicateMaskRef();
  mask.assign(predicate_count, false);
  for (unsigned predicate : local_predicates) {
    assert(predicate < predicate_count);
    assert(!mask[predicate] && "local predicate indices must be unique");
    mask[predicate] = true;
  }
  configurationEpochRef().fetch_add(1, std::memory_order_release);
}

bool PredicateRelationDomain::isConfigured() {
  return configuredPredicateCountRef() > 0;
}

unsigned PredicateRelationDomain::getPredicateCount() {
  return activePredicateCount();
}

unsigned PredicateRelationDomain::getLocalPredicateCount() {
  return activeLocalPredicateCount();
}

unsigned PredicateRelationDomain::getGlobalPredicateCount() {
  return activeGlobalPredicateCount();
}

bool PredicateRelationDomain::isLocalPredicate(unsigned predicate) {
  assert(predicate < activePredicateCount());
  return isConfiguredLocalPredicate(predicate);
}

PredicateRelationDomain::value_type PredicateRelationDomain::zero() {
  const unsigned predicate_count = activePredicateCount();
  return relationFromNode(predicate_count,
                          withRef(getBaseManager(predicate_count), [&] {
                            return logicZero(getBaseManager(predicate_count));
                          }));
}

PredicateRelationDomain::value_type PredicateRelationDomain::one() {
  return relationFromNode(activePredicateCount(),
                          relationIdentityNode(activePredicateCount()));
}

bool PredicateRelationDomain::equal(const value_type &a, const value_type &b) {
  assert(implOf(a)->predicate_count == implOf(b)->predicate_count);
  return implOf(a)->bdd == implOf(b)->bdd;
}

PredicateRelationDomain::value_type
PredicateRelationDomain::combine(const value_type &a, const value_type &b) {
  assert(implOf(a)->predicate_count == implOf(b)->predicate_count);
  DdNode *abdd = implOf(a)->bdd;
  DdNode *bbdd = implOf(b)->bdd;
  if (abdd == bbdd)
    return a;
  const unsigned predicate_count = implOf(a)->predicate_count;
  DdManager *mgr = getBaseManager(predicate_count);
  DdNode *z = logicZero(mgr);
  if (abdd == z)
    return b;
  if (bbdd == z)
    return a;
  return relationFromNode(predicate_count, bddOr(mgr, abdd, bbdd));
}

PredicateRelationDomain::value_type
PredicateRelationDomain::ndetCombine(const value_type &a, const value_type &b) {
  return combine(a, b);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::condCombine(bool phi, const value_type &t,
                                     const value_type &e) {
  return phi ? t : e;
}

PredicateRelationDomain::value_type
PredicateRelationDomain::extend(const value_type &outer,
                                const value_type &inner) {
  assert(implOf(outer)->predicate_count == implOf(inner)->predicate_count);
  const unsigned predicate_count = implOf(outer)->predicate_count;
  return relationFromNode(
      predicate_count,
      baseComposeNode(predicate_count, implOf(outer)->bdd, implOf(inner)->bdd));
}

PredicateRelationDomain::value_type
PredicateRelationDomain::extend_lin(const value_type &outer,
                                    const value_type &inner) {
  return extend(outer, inner);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::subtract(const value_type &a,
                                  const value_type & /*b*/) {
  return a;
}

PredicateRelationDomain::value_type
PredicateRelationDomain::assume(unsigned predicate, bool truthy) {
  const unsigned predicate_count = activePredicateCount();
  assert(predicate < predicate_count);
  DdManager *manager = getBaseManager(predicate_count);
  DdNode *node = relationIdentityNode(predicate_count);
  DdNode *lit =
      truthy
          ? baseVarAt(predicate_count, BaseVarGroup::Cur, predicate)
          : Cudd_Not(baseVarAt(predicate_count, BaseVarGroup::Cur, predicate));
  DdNode *tmp = bddAnd(manager, node, lit);
  Cudd_RecursiveDeref(manager, node);
  return relationFromNode(predicate_count, tmp);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::assignConst(unsigned predicate, bool value) {
  const unsigned predicate_count = activePredicateCount();
  assert(predicate < predicate_count);
  DdManager *manager = getBaseManager(predicate_count);
  DdNode *node = logicOne(manager);
  Cudd_Ref(node);
  for (unsigned i = 0; i < predicate_count; ++i) {
    DdNode *constraint = nullptr;
    if (i == predicate) {
      constraint =
          value ? baseVarAt(predicate_count, BaseVarGroup::Next, i)
                : Cudd_Not(baseVarAt(predicate_count, BaseVarGroup::Next, i));
      Cudd_Ref(constraint);
    } else {
      constraint =
          bddXnor(manager, baseVarAt(predicate_count, BaseVarGroup::Cur, i),
                  baseVarAt(predicate_count, BaseVarGroup::Next, i));
    }
    DdNode *tmp = bddAnd(manager, node, constraint);
    Cudd_RecursiveDeref(manager, constraint);
    Cudd_RecursiveDeref(manager, node);
    node = tmp;
  }
  return relationFromNode(predicate_count, node);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::intersect(const value_type &a, const value_type &b) {
  assert(implOf(a)->predicate_count == implOf(b)->predicate_count);
  DdNode *abdd = implOf(a)->bdd;
  DdNode *bbdd = implOf(b)->bdd;
  if (abdd == bbdd)
    return a;
  const unsigned predicate_count = implOf(a)->predicate_count;
  DdManager *mgr = getBaseManager(predicate_count);
  DdNode *z = logicZero(mgr);
  if (abdd == z)
    return a;
  if (bbdd == z)
    return b;
  return relationFromNode(predicate_count, bddAnd(mgr, abdd, bbdd));
}

PredicateRelationDomain::value_type
PredicateRelationDomain::fromFormula(const PredicateFormula &formula) {
  return formulaRelationImpl(formula);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::guard(const PredicateFormula &formula) {
  return guardRelationImpl(formula);
}

PredicateRelationDomain::value_type PredicateRelationDomain::parallelAssign(
    const std::vector<PredicateUpdate> &updates,
    const std::optional<PredicateFormula> &constraint) {
  return parallelAssignImpl(updates, constraint);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::transpose(const value_type &relation) {
  return transposeRelationImpl(relation);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::project(const value_type &relation) {
  return projectRelationImpl(relation);
}

PredicateRelationDomain::value_type
PredicateRelationDomain::merge(const value_type &lhs, const value_type &rhs) {
  return extend(lhs, project(rhs));
}

PredicateRelationDomain::value_type PredicateRelationDomain::fromTransitions(
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> &transitions) {
  return relationFromTransitionsImpl(activePredicateCount(), transitions);
}

std::vector<std::pair<std::uint64_t, std::uint64_t>>
PredicateRelationDomain::materialize(const value_type &relation) {
  return materializeRelationImpl(relation);
}

PredicateTensorDomain::value_type PredicateTensorDomain::zero() {
  const unsigned predicate_count = activePredicateCount();
  return tensorFromNode(predicate_count,
                        withRef(getTensorManager(predicate_count), [&] {
                          return logicZero(getTensorManager(predicate_count));
                        }));
}

PredicateTensorDomain::value_type PredicateTensorDomain::one() {
  return tensorFromNode(activePredicateCount(),
                        tensorIdentityNode(activePredicateCount()));
}

bool PredicateTensorDomain::equal(const value_type &a, const value_type &b) {
  assert(implOf(a)->predicate_count == implOf(b)->predicate_count);
  return implOf(a)->bdd == implOf(b)->bdd;
}

PredicateTensorDomain::value_type
PredicateTensorDomain::combine(const value_type &a, const value_type &b) {
  assert(implOf(a)->predicate_count == implOf(b)->predicate_count);
  DdNode *abdd = implOf(a)->bdd;
  DdNode *bbdd = implOf(b)->bdd;
  if (abdd == bbdd)
    return a;
  const unsigned predicate_count = implOf(a)->predicate_count;
  DdManager *mgr = getTensorManager(predicate_count);
  DdNode *z = logicZero(mgr);
  if (abdd == z)
    return b;
  if (bbdd == z)
    return a;
  return tensorFromNode(predicate_count, bddOr(mgr, abdd, bbdd));
}

PredicateTensorDomain::value_type
PredicateTensorDomain::ndetCombine(const value_type &a, const value_type &b) {
  return combine(a, b);
}

PredicateTensorDomain::value_type
PredicateTensorDomain::condCombine(bool phi, const value_type &t,
                                   const value_type &e) {
  return phi ? t : e;
}

PredicateTensorDomain::value_type
PredicateTensorDomain::extend(const value_type &outer,
                              const value_type &inner) {
  assert(implOf(outer)->predicate_count == implOf(inner)->predicate_count);
  const unsigned predicate_count = implOf(outer)->predicate_count;
  return tensorFromNode(predicate_count,
                        tensorComposeNode(predicate_count, implOf(outer)->bdd,
                                          implOf(inner)->bdd));
}

PredicateTensorDomain::value_type
PredicateTensorDomain::extend_lin(const value_type &outer,
                                  const value_type &inner) {
  return extend(outer, inner);
}

PredicateTensorDomain::value_type
PredicateTensorDomain::subtract(const value_type &a, const value_type & /*b*/) {
  return a;
}

PredicateTensorDomain::value_type
PredicateTensorDomain::couple(const PredicateRelation &lhs,
                              const PredicateRelation &rhs) {
  return coupleRelationImpl(lhs, rhs);
}

PredicateRelation PredicateTensorDomain::readout(const value_type &relation) {
  return readoutTensorImpl(relation);
}

PredicateTensorDomain::value_type
PredicateTensorDomain::projectT(const value_type &relation) {
  return projectTensorImpl(relation);
}

PredicateTensorDomain::value_type
PredicateTensorDomain::merge(const value_type &lhs, const value_type &rhs) {
  return extend(lhs, projectT(rhs));
}

bool PredicateTensorDomain::validatePaperLaws() {
  if (!PredicateRelationDomain::isConfigured())
    return false;

  static std::mutex cache_mu;
  static std::unordered_map<std::string, bool> cache;

  const std::string key = currentPredicateConfigurationKey();
  {
    std::lock_guard<std::mutex> lock(cache_mu);
    const auto it = cache.find(key);
    if (it != cache.end())
      return it->second;
  }

  const auto base_samples = validationBaseSamples();
  const auto tensor_samples = validationTensorSamples(base_samples);
  const bool valid =
      validatePredicateTensorCoreLaws(base_samples, tensor_samples) &&
      validatePredicateTensorProjectionLaws(base_samples, tensor_samples);

  {
    std::lock_guard<std::mutex> lock(cache_mu);
    cache[key] = valid;
  }
  return valid;
}

PredicateTensorDomain::value_type PredicateTensorDomain::fromTransitions(
    const std::vector<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t,
                                 std::uint64_t>> &transitions) {
  return tensorFromTransitionsImpl(activePredicateCount(), transitions);
}

std::vector<
    std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>>
PredicateTensorDomain::materialize(const value_type &relation) {
  return materializeTensorImpl(relation);
}

} // namespace npa
