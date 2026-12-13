#define DEBUG_TYPE "sraa"
#include "Alias/Specialized/SRAA/StrictRelationAliasAnalysis.h"

#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Argument.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/User.h"
#include "llvm/Pass.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Specialized/SRAA/RangeAnalysis.h"

#include <ctime>
#include <utility>

using namespace llvm;

extern unsigned MAX_BIT_INT;
extern APInt Min;
extern APInt Max;
extern APInt Zero;

Primitives StrictRelations::P;

namespace {
std::vector<StrictRelations::Variable *> *global_id_to_var = nullptr;
} // namespace

STATISTIC(NumVariablesConst, "Number of variables in constraints");
STATISTIC(NumConstraints, "Number of constraints");
STATISTIC(NumResolve, "Number of resolve operations");
STATISTIC(NumNodes, "Number of dep graph nodes");
STATISTIC(NumEdges, "Number of dep graph edges");
STATISTIC(NumQueries, "Number of alias queries received");
STATISTIC(NumNoAlias, "Number of NoAlias answers");
STATISTIC(NumNoAlias1, "Number of NoAlias answers in test 1");
STATISTIC(NumNoAlias2, "Number of NoAlias answers in test 2");
STATISTIC(NumNoAlias3, "Number of NoAlias answers in test 3");
STATISTIC(NumEvil, "Number of evil things that happened");

// Register this pass...
char StrictRelations::ID = 0;
static RegisterPass<StrictRelations>
    X("sraa", "Strict relations alias analysis", false, false);
// AnalysisGroup<AliasAnalysis> was removed in newer LLVM; registration omitted.

////////////////////////////////////////////////////////////////////////////////
// VariableSet implementation
StrictRelations::VariableSet::VariableSet() : idToVar(global_id_to_var) {}

void StrictRelations::VariableSet::insert(Variable *v) { set.set(v->id); }

int StrictRelations::VariableSet::count(const Variable *v) const {
  return set.test(v->id) ? 1 : 0;
}

unsigned StrictRelations::VariableSet::bitOf(const Variable *v) const {
  return v->id;
}

void StrictRelations::VariableSet::erase(const Variable *v) { set.reset(v->id); }

////////////////////////////////////////////////////////////////////////////////
// Primitives class implementation
// Returns the sum of previous elements of vector
int Primitives::getSumBehind(const std::vector<int> &v, unsigned int i) {
  int s = 0;
  if (i > v.size())
    i = v.size();
  for (int j = static_cast<int>(i) - 1; j >= 0; j--)
    s += v[j];
  return s;
}

// Returns the type of the ith element inside type
Type *Primitives::getTypeInside(Type *type, int i) {
  if (type->isPointerTy())
    return type->getPointerElementType();
  else if (type->isArrayTy())
    return type->getArrayElementType();
  else if (type->isStructTy())
    return type->getStructElementType(i);
  else if (type->isVectorTy())
    return type->getScalarType();
  else
    return NULL;
}

// Returns the number of primitive elements of type
int Primitives::getNumPrimitives(Type *type) {
  auto cached = NumPrimitives.find(type);
  if (cached != NumPrimitives.end())
    return cached->second;

  int np;
  if (type->isArrayTy()) {
    int num = type->getArrayNumElements();
    Type *arrtype = type->getArrayElementType();
    int arrtypenum = getNumPrimitives(arrtype);
    np = num * arrtypenum;
  } else if (type->isStructTy()) {
    int num = type->getStructNumElements();
    np = 0;
    for (int i = 0; i < num; i++) {
      Type *structelemtype = type->getStructElementType(i);
      np += getNumPrimitives(structelemtype);
    }
  } else if (type->isVectorTy()) {
    int num = cast<VectorType>(type)->getElementCount().getKnownMinValue();
    Type *arrtype = type->getScalarType();
    int arrtypenum = getNumPrimitives(arrtype);
    np = num * arrtypenum;
  } else {
    np = type->getPrimitiveSizeInBits();
    if (np == 0)
      np = 1;
  }

  NumPrimitives.try_emplace(type, np);
  return np;
}

// Returns a vector with the primitive layout of type
const std::vector<int> &Primitives::getPrimitiveLayout(Type *type) {
  auto cached = PrimitiveLayouts.find(type);
  if (cached != PrimitiveLayouts.end())
    return cached->second;

  std::vector<int> pm;
  if (type->isArrayTy()) {
    int num = type->getArrayNumElements();
    Type *arrtype = type->getArrayElementType();
    int arrtypenum = getNumPrimitives(arrtype);
    pm.assign(num, arrtypenum);
  } else if (type->isStructTy()) {
    int num = type->getStructNumElements();
    pm.resize(num);
    for (int i = 0; i < num; i++) {
      Type *structelemtype = type->getStructElementType(i);
      pm[i] = getNumPrimitives(structelemtype);
    }
  } else if (type->isVectorTy()) {
    int num = cast<VectorType>(type)->getElementCount().getKnownMinValue();
    Type *arrtype = type->getScalarType();
    int arrtypenum = getNumPrimitives(arrtype);
    pm.assign(num, arrtypenum);
  } else {
    pm.assign(1, 1);
  }
  return PrimitiveLayouts.emplace(type, std::move(pm)).first->second;
}

////////////////////////////////////////////////////////////////////////////////
// StrictRelations definitions
StrictRelations::~StrictRelations() {
  phases += test1 + test2 + test3;
  errs() << "------------------------------------------\n";
  errs() << "                Times                     \n";
  errs() << "------------------------------------------\n";
  errs() << "Total time: " << phases << "\n";
  errs() << "Constraint collection time: " << phase1 << "\n";
  errs() << "Dependence graph time: " << phase2 << "\n";
  errs() << "Worklist time: " << phase3 << "\n";
  errs() << "Test 1 time: " << test1 << "\n";
  errs() << "Test 2 time: " << test2 << "\n";
  errs() << "Test 3 time: " << test3 << "\n";
  errs() << "------------------------------------------\n";

  delete wle;
  for (auto &KV : variables)
    delete KV.second;
  for (auto &KV : nodes) {
    for (DepEdge *E : KV.second->inedges)
      delete E;
    delete KV.second;
  }
}

void StrictRelations::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.addRequired<InterProceduralRA<Cousot>>();
  AU.setPreservesAll();
}

StrictRelations::Variable *StrictRelations::getOrCreateVar(const Value *V) {
  auto Ins = variables.try_emplace(V, nullptr);
  if (Ins.second) {
    unsigned Id = static_cast<unsigned>(idToVar.size());
    Variable *Var = new Variable(V, Id);
    idToVar.push_back(Var);
    Ins.first->second = Var;
  }
  return Ins.first->second;
}

// Compares Values
StrictRelations::CompareResult StrictRelations::compareValues(const Value *V1,
                                                              const Value *V2) {
  auto it1 = variables.find(V1);
  if (it1 != variables.end()) {
    auto it2 = variables.find(V2);
    if (it2 != variables.end()) {
      Variable *a = it1->second, *b = it2->second;
      if (a->GT.count(b))
        return L;
      else if (a->LT.count(b))
        return G;
    }
  }
  Range r1 = (V1 == NULL) ? Range(Zero, Zero) : RA->getRange(V1);
  Range r2 = (V2 == NULL) ? Range(Zero, Zero) : RA->getRange(V2);

  if (r1.getLower().eq(r2.getLower()) && r1.getUpper().eq(r2.getUpper()))
    return E;
  else if (r1.getUpper().slt(r2.getLower()))
    return L;
  else if (r2.getUpper().slt(r1.getLower()))
    return G;

  return N;
}

// Compares GEPs by comparing pairs of operands
bool StrictRelations::disjointGEPs(const GetElementPtrInst *G1,
                                   const GetElementPtrInst *G2) {
  CompareResult r = E;
  const auto *i1 = G1->idx_begin();
  const auto *i2 = G2->idx_begin();
  const auto *ie1 = G1->idx_end();
  const auto *ie2 = G2->idx_end();
  while ((i1 != ie1) || (i2 != ie2)) {
    const Value *v1 = (i1 == ie1) ? NULL : i1->get();
    const Value *v2 = (i2 == ie2) ? NULL : i2->get();
    CompareResult c = compareValues(v1, v2);
    if (c == L) {
      r = (r == L || r == E) ? L : N;
    } else if (c == G) {
      r = (r == G || r == E) ? G : N;
    } else if (c == N) {
      return false;
    }

    if (i1 != ie1)
      i1++;
    if (i2 != ie2)
      i2++;
  }

  return r == L || r == G;
}

static inline bool diff(const Range &r1, const Range &r2) {
  return r1.getLower().sgt(r2.getUpper()) || r2.getLower().sgt(r1.getUpper());
}

AliasResult StrictRelations::alias(const MemoryLocation &LocA,
                                   const MemoryLocation &LocB) {
  NumQueries++;
  const Value *p1 = LocA.Ptr;
  const Value *p2 = LocB.Ptr;
  auto n1 = nodes.find(p1);
  auto n2 = nodes.find(p2);
  // Pointers unknown to the dependence graph cannot be disambiguated.
  if (n1 == nodes.end() || n2 == nodes.end())
    return AliasResult::MayAlias;

  DepNode *dp1 = n1->second;
  DepNode *dp2 = n2->second;
  if (dp1->findMustAliasRep() == dp2->findMustAliasRep())
    return AliasResult::MustAlias;

  if (aliastest3(dp1, dp2) || aliastest2(p1, p2) || aliastest1(dp1, dp2)) {
    NumNoAlias++;
    return AliasResult::NoAlias;
  }
  return AliasResult::MayAlias;
}

// Per-query wall-clock accounting.  clock() is a system call, so it is only
// sampled when -sraa-time-queries is given; otherwise the timers cost nothing.
static cl::opt<bool>
    TimeQueries("sraa-time-queries",
                cl::desc("Measure the time spent in each SRAA alias test"),
                cl::init(false), cl::Hidden);

namespace {
class QueryTimer {
  float &acc;
  clock_t start;
  const bool on;

public:
  explicit QueryTimer(float &Acc) : acc(Acc), start(0), on(TimeQueries) {
    if (on)
      start = clock();
  }
  ~QueryTimer() {
    if (on)
      acc += ((float)(clock() - start)) / CLOCKS_PER_SEC;
  }
};
} // namespace

bool StrictRelations::aliastest1(DepNode *dp1, DepNode *dp2) {
  QueryTimer timer(test1);

  if (!dp1 || !dp2)
    return false;

  if (dp1->local_root != dp2->local_root)
    return false;

  if (!dp1->in_cycle) {
    // Acyclic local tree: align depths and walk up in lockstep to LCA.
    DepNode *cur1 = dp1;
    DepNode *cur2 = dp2;
    Range off1(Zero, Zero);
    Range off2(Zero, Zero);
    int d1 = cur1->local_depth;
    int d2 = cur2->local_depth;

    while (d1 > d2) {
      off1 = off1.add(cur1->local_edge_range);
      cur1 = cur1->local_parent;
      --d1;
    }
    while (d2 > d1) {
      off2 = off2.add(cur2->local_edge_range);
      cur2 = cur2->local_parent;
      --d2;
    }
    while (cur1 != cur2) {
      off1 = off1.add(cur1->local_edge_range);
      cur1 = cur1->local_parent;
      off2 = off2.add(cur2->local_edge_range);
      cur2 = cur2->local_parent;
    }
    if (diff(off1, off2)) {
      NumNoAlias1++;
      return true;
    }
    return false;
  }

  // Rare lonely-cycle case: record first-seen offset along dp2's path, then
  // find the closest node along dp1's path that intersects it.
  DenseMap<DepNode *, Range> path2;
  DepNode *cur2 = dp2;
  Range off2(Zero, Zero);
  while (path2.try_emplace(cur2, off2).second && cur2->local_parent) {
    off2 = off2.add(cur2->local_edge_range);
    cur2 = cur2->local_parent;
  }

  SmallPtrSet<DepNode *, 16> seen1;
  DepNode *cur1 = dp1;
  Range off1(Zero, Zero);
  while (seen1.insert(cur1).second) {
    auto It2 = path2.find(cur1);
    if (It2 != path2.end()) {
      if (diff(off1, It2->second)) {
        NumNoAlias1++;
        return true;
      }
      return false;
    }
    if (!cur1->local_parent)
      break;
    off1 = off1.add(cur1->local_edge_range);
    cur1 = cur1->local_parent;
  }
  return false;
}

bool StrictRelations::aliastest2(const Value *p1, const Value *p2) {
  QueryTimer timer(test2);

  auto it1 = variables.find(p1);
  auto it2 = variables.find(p2);
  if (it1 != variables.end() && it2 != variables.end()) {
    Variable *v1 = it1->second;
    Variable *v2 = it2->second;
    if (v1->LT.count(v2) || v1->GT.count(v2)) {
      NumNoAlias2++;
      return true;
    }
  }
  if (const GetElementPtrInst *gep1 = dyn_cast<GetElementPtrInst>(p1)) {
    if (const GetElementPtrInst *gep2 = dyn_cast<GetElementPtrInst>(p2)) {
      auto b1 = nodes.find(gep1->getPointerOperand());
      auto b2 = nodes.find(gep2->getPointerOperand());
      if (b1 != nodes.end() && b2 != nodes.end() &&
          b1->second->findMustAliasRep() == b2->second->findMustAliasRep()) {
        if (disjointGEPs(gep1, gep2)) {
          NumNoAlias2++;
          return true;
        }
        return false;
      }
    }
  }
  return false;
}

bool StrictRelations::aliastest3(DepNode *dp1, DepNode *dp2) {
  QueryTimer timer(test3);

  if (dp1->unk || dp2->unk)
    return false;

  if (dp1->inedges.empty() && !dp1->arg && !dp1->alloca && !dp1->global)
    return false;

  if (dp2->inedges.empty() && !dp2->arg && !dp2->alloca && !dp2->global)
    return false;

  if (dp1->arg && !dp2->arg && !dp2->global) {
    NumNoAlias3++;
    return true;
  }

  if (dp2->arg && !dp1->arg && !dp1->global) {
    NumNoAlias3++;
    return true;
  }

  if (dp1->locs.empty() || dp2->locs.empty())
    return false;

  // Two pointers may alias iff they may derive from a common allocation site.
  if (dp1->locs.intersects(dp2->locs))
    return false;

  NumNoAlias3++;
  return true;
}

bool StrictRelations::runOnModule(Module &M) {
  specMgr_.initialize(M);
  RA = &getAnalysis<InterProceduralRACousot>();
  wle = new WorkListEngine();
  global_id_to_var = &idToVar;
  test1 = 0;
  test2 = 0;
  test3 = 0;

  clock_t t0 = clock();
  DEBUG_WITH_TYPE("phases", errs() << "Collecting constraints.\n");
  DenseMap<const GetElementPtrInst *, Range> gepRanges;
  collectConstraintsFromModule(M, gepRanges);
  NumVariablesConst = variables.size();
  clock_t t1 = clock();
  phase1 = ((float)(t1 - t0)) / CLOCKS_PER_SEC;

  DEBUG_WITH_TYPE("phases", errs() << "Building dependence graph.\n");
  buildDepGraph(M, gepRanges);
  collectTypes();
  propagateTypes();
  for (auto &KV : nodes)
    KV.second->computePathToRoot();
  clock_t t2 = clock();
  phase2 = ((float)(t2 - t1)) / CLOCKS_PER_SEC;

  DEBUG_WITH_TYPE("worklist", wle->printConstraints(errs()));
  DEBUG_WITH_TYPE("phases", errs() << "Running WorkList engine.\n");
  wle->solve();
  clock_t t3 = clock();
  phase3 = ((float)(t3 - t2)) / CLOCKS_PER_SEC;

  for (auto &KV : variables) {
    if (KV.second->GT.intersects(KV.second->LT))
      NumEvil++;
  }

  DEBUG_WITH_TYPE("results", {
    errs() << "-------------------------\nResults: \n";
    for (auto &KV : variables) {
      KV.second->printStrictRelations(errs());
    }
  });

  DEBUG_WITH_TYPE("phases", errs() << "Finished.\n");
  phases = phase1 + phase2 + phase3;

  return false;
}

// This function processes the indexes of a GEP operation and returns
// the actual bitwise range of its offset;
Range StrictRelations::processGEP(const Value *Base, const Use *idx_begin,
                                  const Use *idx_end) {
  Range r;
  Type *base_ptr_type = Base->getType();
  int base_ptr_num_primitive = StrictRelations::P.getNumPrimitives(
      base_ptr_type->getPointerElementType());

  // parse first index
  Value *indx = idx_begin->get();

  if (ConstantInt *cint = dyn_cast<ConstantInt>(indx)) {
    int constant = cint->getSExtValue();
    r.setLower(APInt(MAX_BIT_INT, base_ptr_num_primitive * constant));
    r.setUpper(APInt(MAX_BIT_INT, base_ptr_num_primitive * constant));
  } else {
    Range a = RA->getRange(indx);
    if (a.getLower().eq(Min))
      r.setLower(Min);
    else
      r.setLower(APInt(MAX_BIT_INT, base_ptr_num_primitive) * a.getLower());
    if (a.getUpper().eq(Max))
      r.setUpper(Max);
    else
      r.setUpper(APInt(MAX_BIT_INT, base_ptr_num_primitive) * a.getUpper());
  }

  // parse sequential indexes
  int index = 0;
  for (int i = 1; (idx_begin + i) != idx_end; i++) {
    base_ptr_type = StrictRelations::P.getTypeInside(base_ptr_type, index);
    const std::vector<int> &base_ptr_primitive_layout =
        StrictRelations::P.getPrimitiveLayout(base_ptr_type);

    Value *indx = (idx_begin + i)->get();
    if (ConstantInt *cint = dyn_cast<ConstantInt>(indx)) {
      int constant = cint->getSExtValue();

      APInt addons(MAX_BIT_INT, StrictRelations::P.getSumBehind(
                                    base_ptr_primitive_layout, constant));
      r = r.add(Range(addons, addons));

      index = constant;
    } else {
      Range a = StrictRelations::RA->getRange(indx);

      r = r.add(Range(APInt(MAX_BIT_INT, StrictRelations::P.getSumBehind(
                                             base_ptr_primitive_layout,
                                             a.getLower().getSExtValue())),
                      APInt(MAX_BIT_INT, StrictRelations::P.getSumBehind(
                                             base_ptr_primitive_layout,
                                             a.getUpper().getSExtValue()))));

      index = 0;
    }
  }
  return r;
}

void StrictRelations::collectConstraintsFromModule(
    Module &M, DenseMap<const GetElementPtrInst *, Range> &gepRanges) {
  DenseMap<const CmpInst *, std::pair<std::pair<const Value *, const Value *>,
                                      std::pair<const Value *, const Value *>>>
      sigmas;

  auto addBinaryConstraint = [&](Constraint *c, Variable *v1, Variable *v2) {
    NumConstraints++;
    v1->constraints.insert(c);
    v2->constraints.insert(c);
    wle->add(c);
  };

  for (Module::iterator m = M.begin(), me = M.end(); m != me; ++m) {
    for (Function::iterator b = m->begin(), be = m->end(); b != be; ++b) {
      for (BasicBlock::iterator I = b->begin(), ie = b->end(); I != ie; ++I) {
        Instruction &Inst = *I;
        // Addition
        if (isa<llvm::BinaryOperator>(&Inst) &&
            Inst.getOpcode() == Instruction::Add) {
          Variable *varI = getOrCreateVar(&Inst);
          Value *op1 = Inst.getOperand(0);
          Value *op2 = Inst.getOperand(1);
          Range r1 = RA->getRange(op1);
          Range r2 = RA->getRange(op2);

          if (r1.getLower().eq(Zero) && r1.getUpper().eq(Zero)) {
            Variable *v2 = getOrCreateVar(op2);
            varI->coalesce(v2);
            addBinaryConstraint(new REQ(wle, varI, v2), varI, v2);
          } else if (r1.getLower().sgt(Zero)) {
            Variable *v2 = getOrCreateVar(op2);
            addBinaryConstraint(new LT(wle, v2, varI), varI, v2);
          } else if (r1.getLower().sge(Zero)) {
            Variable *v2 = getOrCreateVar(op2);
            addBinaryConstraint(new LE(wle, v2, varI), varI, v2);
          } else if (r1.getUpper().slt(Zero)) {
            Variable *v2 = getOrCreateVar(op2);
            addBinaryConstraint(new LT(wle, varI, v2), varI, v2);
          } else if (r1.getUpper().sle(Zero)) {
            Variable *v2 = getOrCreateVar(op2);
            addBinaryConstraint(new LE(wle, varI, v2), varI, v2);
          }

          if (r2.getLower().eq(Zero) && r2.getUpper().eq(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            varI->coalesce(v1);
            addBinaryConstraint(new REQ(wle, varI, v1), varI, v1);
          } else if (r2.getLower().sgt(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LT(wle, v1, varI), varI, v1);
          } else if (r2.getLower().sge(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LE(wle, v1, varI), varI, v1);
          } else if (r2.getUpper().slt(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LT(wle, varI, v1), varI, v1);
          } else if (r2.getUpper().sle(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LE(wle, varI, v1), varI, v1);
          }
        }
        // Subtraction
        else if (isa<llvm::BinaryOperator>(&Inst) &&
                 Inst.getOpcode() == Instruction::Sub) {
          Variable *varI = getOrCreateVar(&Inst);
          Value *op1 = Inst.getOperand(0);
          Value *op2 = Inst.getOperand(1);
          Range r1 = RA->getRange(op1);
          Range r2 = RA->getRange(op2);

          if (r1.getLower().eq(Zero) && r1.getUpper().eq(Zero)) {
            if (r2.getLower().eq(Zero) && r2.getUpper().eq(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              varI->coalesce(v2);
              addBinaryConstraint(new REQ(wle, varI, v2), varI, v2);
            } else if (r2.getLower().sgt(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, varI, v2), varI, v2);
            } else if (r2.getLower().sge(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LE(wle, varI, v2), varI, v2);
            } else if (r2.getUpper().slt(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, v2, varI), varI, v2);
            } else if (r2.getUpper().sle(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LE(wle, v2, varI), varI, v2);
            }
          } else if (r1.getLower().sgt(Zero)) {
            if (r2.getLower().eq(Zero) && r2.getUpper().eq(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, v2, varI), varI, v2);
            } else if (r2.getLower().sgt(Zero) || r2.getLower().sge(Zero)) {
              // nothing
            } else if (r2.getUpper().slt(Zero) || r2.getUpper().sle(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, v2, varI), varI, v2);
            }
          } else if (r1.getLower().sge(Zero)) {
            if (r2.getLower().eq(Zero) && r2.getUpper().eq(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LE(wle, v2, varI), varI, v2);
            } else if (r2.getLower().sgt(Zero) || r2.getLower().sge(Zero)) {
              // nothing
            } else if (r2.getUpper().slt(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, v2, varI), varI, v2);
            } else if (r2.getUpper().sle(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LE(wle, v2, varI), varI, v2);
            }
          } else if (r1.getUpper().slt(Zero)) {
            if (r2.getLower().eq(Zero) && r2.getUpper().eq(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, varI, v2), varI, v2);
            } else if (r2.getLower().sgt(Zero) || r2.getLower().sge(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, varI, v2), varI, v2);
            }
          } else if (r1.getUpper().sle(Zero)) {
            if (r2.getLower().eq(Zero) && r2.getUpper().eq(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LE(wle, varI, v2), varI, v2);
            } else if (r2.getLower().sgt(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LT(wle, varI, v2), varI, v2);
            } else if (r2.getLower().sge(Zero)) {
              Variable *v2 = getOrCreateVar(op2);
              addBinaryConstraint(new LE(wle, varI, v2), varI, v2);
            }
          }

          if (r2.getLower().eq(Zero) && r2.getUpper().eq(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            varI->coalesce(v1);
            addBinaryConstraint(new REQ(wle, varI, v1), varI, v1);
          } else if (r2.getLower().sgt(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LT(wle, varI, v1), varI, v1);
          } else if (r2.getLower().sge(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LE(wle, varI, v1), varI, v1);
          } else if (r2.getUpper().slt(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LT(wle, v1, varI), varI, v1);
          } else if (r2.getUpper().sle(Zero)) {
            Variable *v1 = getOrCreateVar(op1);
            addBinaryConstraint(new LE(wle, v1, varI), varI, v1);
          }
        }
        // GEP Instruction
        else if (const GetElementPtrInst *p = dyn_cast<GetElementPtrInst>(&Inst)) {
          Variable *varI = getOrCreateVar(&Inst);
          const Value *base = p->getPointerOperand();
          Range r = processGEP(base, p->idx_begin(), p->idx_end());
          gepRanges.try_emplace(p, r);

          if (r.getLower().eq(Zero) && r.getUpper().eq(Zero)) {
            Variable *vBase = getOrCreateVar(base);
            varI->coalesce(vBase);
            addBinaryConstraint(new REQ(wle, varI, vBase), varI, vBase);
          } else if (r.getLower().sgt(Zero)) {
            Variable *vBase = getOrCreateVar(base);
            addBinaryConstraint(new LT(wle, vBase, varI), varI, vBase);
          } else if (r.getLower().sge(Zero)) {
            Variable *vBase = getOrCreateVar(base);
            addBinaryConstraint(new LE(wle, vBase, varI), varI, vBase);
          } else if (r.getUpper().slt(Zero)) {
            Variable *vBase = getOrCreateVar(base);
            addBinaryConstraint(new LT(wle, varI, vBase), varI, vBase);
          } else if (r.getUpper().sle(Zero)) {
            Variable *vBase = getOrCreateVar(base);
            addBinaryConstraint(new LE(wle, varI, vBase), varI, vBase);
          }
        }
        // Sigma
        else if (const PHINode *p = dyn_cast<PHINode>(&Inst)) {
          if (p->getNumIncomingValues() == 1) {
            Variable *varI = getOrCreateVar(&Inst);
            const BasicBlock *cmpBB = p->getIncomingBlock(0);

            const BranchInst *br =
                dyn_cast<BranchInst>(cmpBB->getTerminator());
            if (!br) {
              errs() << "Error on evaluating sigma!\n";
              continue;
            }
            const BasicBlock *curBB = p->getParent();
            bool trueSigma = curBB == br->getSuccessor(0);

            if (!br->isConditional()) {
              errs() << "Error on evaluating sigma!\n";
              continue;
            }
            const CmpInst *cmpInst = dyn_cast<CmpInst>(br->getCondition());
            if (!cmpInst) {
              errs() << "Error on evaluating sigma!\n";
              continue;
            }
            bool leftSide = p->getIncomingValue(0) == cmpInst->getOperand(0);
            if (leftSide && trueSigma)
              sigmas[cmpInst].first.first = p;
            else if (leftSide && !trueSigma)
              sigmas[cmpInst].first.second = p;
            else if (!leftSide && trueSigma)
              sigmas[cmpInst].second.first = p;
            else
              sigmas[cmpInst].second.second = p;

            const Value *op = p->getIncomingValue(0);
            Variable *vOp = getOrCreateVar(op);
            addBinaryConstraint(new EQ(wle, varI, vOp), varI, vOp);
          } else {
            Variable *varI = getOrCreateVar(&Inst);
            SmallVector<StrictRelations::Variable *, 4> vset;
            SmallPtrSet<StrictRelations::Variable *, 4> seen;
            vset.reserve(p->getNumIncomingValues());
            for (unsigned i = 0, e = p->getNumIncomingValues(); i < e; i++) {
              const Value *op = p->getIncomingValue(i);
              Variable *vOp = getOrCreateVar(op);
              if (seen.insert(vOp).second)
                vset.push_back(vOp);
            }
            Constraint *c = new PHI(wle, varI, std::move(vset));
            NumConstraints++;
            varI->constraints.insert(c);
            for (auto *vOp : seen)
              vOp->constraints.insert(c);
            wle->add(c);
          }
        }
        // Bitcasts and such
        else if (isa<BitCastInst>(&Inst) || isa<SExtInst>(&Inst) ||
                 isa<ZExtInst>(&Inst)) {
          Variable *varI = getOrCreateVar(&Inst);
          const Value *op = Inst.getOperand(0);
          Variable *vOp = getOrCreateVar(op);
          varI->coalesce(vOp);
          addBinaryConstraint(new REQ(wle, varI, vOp), varI, vOp);
        }
      }
    }
  }

  for (auto &entry : sigmas) {
    CmpInst::Predicate pred = entry.first->getPredicate();
    const auto &lr = entry.second;

    auto emitLT = [&](const Value *a, const Value *b) {
      if (!a || !b)
        return;
      auto itA = variables.find(a);
      auto itB = variables.find(b);
      if (itA != variables.end() && itB != variables.end())
        addBinaryConstraint(new LT(wle, itA->second, itB->second), itA->second,
                            itB->second);
    };
    auto emitLE = [&](const Value *a, const Value *b) {
      if (!a || !b)
        return;
      auto itA = variables.find(a);
      auto itB = variables.find(b);
      if (itA != variables.end() && itB != variables.end())
        addBinaryConstraint(new LE(wle, itA->second, itB->second), itA->second,
                            itB->second);
    };
    auto emitREQ = [&](const Value *a, const Value *b) {
      if (!a || !b)
        return;
      auto itA = variables.find(a);
      auto itB = variables.find(b);
      if (itA != variables.end() && itB != variables.end()) {
        itA->second->coalesce(itB->second);
        addBinaryConstraint(new REQ(wle, itA->second, itB->second),
                            itA->second, itB->second);
      }
    };

    if (pred == CmpInst::ICMP_UGT || pred == CmpInst::ICMP_SGT) {
      emitLT(lr.second.first, lr.first.first);
      emitLE(lr.first.second, lr.second.second);
    } else if (pred == CmpInst::ICMP_UGE || pred == CmpInst::ICMP_SGE) {
      emitLE(lr.second.first, lr.first.first);
      emitLT(lr.first.second, lr.second.second);
    } else if (pred == CmpInst::ICMP_ULT || pred == CmpInst::ICMP_SLT) {
      emitLT(lr.first.first, lr.second.first);
      emitLE(lr.second.second, lr.first.second);
    } else if (pred == CmpInst::ICMP_ULE || pred == CmpInst::ICMP_SLE) {
      emitLE(lr.first.first, lr.second.first);
      emitLT(lr.second.second, lr.first.second);
    } else if (pred == CmpInst::ICMP_EQ) {
      emitREQ(lr.first.first, lr.second.first);
    } else if (pred == CmpInst::ICMP_NE) {
      emitREQ(lr.first.second, lr.second.second);
    }
  }
}

void StrictRelations::DepNode::coalesce(StrictRelations::DepNode *other) {
  DepNode *r1 = findMustAliasRep();
  DepNode *r2 = other->findMustAliasRep();
  if (r1 == r2)
    return;
  if (r1->mustaliasSize < r2->mustaliasSize)
    std::swap(r1, r2);
  r2->mustaliasRep = r1;
  r1->mustaliasSize += r2->mustaliasSize;
}

void StrictRelations::buildDepGraph(
    Module &M, const DenseMap<const GetElementPtrInst *, Range> &gepRanges) {
  DenseSet<const Value *> pointers;
  for (auto &GV : M.globals()) {
    pointers.insert(&GV);
  }
  for (auto &F : M) {
    for (auto &Arg : F.args()) {
      if (Arg.getType()->isPointerTy())
        pointers.insert(&Arg);
    }
    for (inst_iterator I = inst_begin(&F), E = inst_end(&F); I != E; ++I) {
      const Instruction *i = &*I;
      if (i->getType()->isPointerTy())
        pointers.insert(i);
      for (const Value *oper : i->operands()) {
        if (oper->getType()->isPointerTy())
          pointers.insert(oper);
      }
    }
  }

  NumNodes = pointers.size();
  nodes.reserve(pointers.size());
  std::vector<std::pair<const Value *, DepNode *>> snapshot;
  snapshot.reserve(pointers.size());
  for (const auto *i : pointers) {
    DepNode *N = new DepNode(i);
    nodes.try_emplace(i, N);
    snapshot.emplace_back(i, N);
  }

  auto getNode = [&](const Value *V) -> DepNode * {
    auto Ins = nodes.try_emplace(V, nullptr);
    if (Ins.second)
      Ins.first->second = new DepNode(V);
    return Ins.first->second;
  };

  DenseMap<const Function *, SmallVector<const Value *, 2>> returnValues;
  auto getReturnValues =
      [&](Function *CF) -> const SmallVectorImpl<const Value *> & {
    auto It = returnValues.find(CF);
    if (It != returnValues.end())
      return It->second;
    SmallVector<const Value *, 2> Rets;
    for (auto j = inst_begin(CF), e = inst_end(CF); j != e; j++)
      if (const auto *RI = dyn_cast<ReturnInst>(&*j))
        Rets.push_back(RI->getReturnValue());
    return returnValues.try_emplace(CF, std::move(Rets)).first->second;
  };

  for (auto &entry : snapshot) {
    const Value *V = entry.first;
    DepNode *N = entry.second;
    if (const Argument *p = dyn_cast<Argument>(V)) {
      const Function *F = p->getParent();
      for (const User *u : F->users()) {
        if (const CallInst *caller = dyn_cast<CallInst>(u)) {
          unsigned anum = caller->arg_size();
          unsigned ano = p->getArgNo();
          if (ano < anum) {
            const Value *base = caller->getArgOperand(ano);
            DepNode::addEdge(N, getNode(base), Range(Zero, Zero));
            NumEdges++;
          } else {
            DEBUG_WITH_TYPE("errors",
                            errs() << "!: ERROR (Not enough arguments):\n");
            DEBUG_WITH_TYPE("errors", errs() << *p << " " << ano << "\n");
            DEBUG_WITH_TYPE("errors", errs() << *u << "\n");
            N->unk = true;
            auto to_remove = N->inedges;
            for (auto *e : to_remove)
              DepEdge::deleteEdge(e);
            return;
          }
        }
      }
    } else if (const CallInst *p = dyn_cast<CallInst>(V)) {
      Function *CF = p->getCalledFunction();
      if (CF) {
        if (specMgr_.getCategory(CF) ==
            lotus::alias::FunctionCategory::Reallocator) {
          const Value *base = p->getOperand(0);
          DepNode::addEdge(N, getNode(base), Range(Zero, Zero));
          NumEdges++;
        } else {
          for (const Value *ret_ptr : getReturnValues(CF)) {
            DepNode::addEdge(N, getNode(ret_ptr), Range(Zero, Zero));
            NumEdges++;
          }
        }
      }
    } else if (const GetElementPtrInst *p = dyn_cast<GetElementPtrInst>(V)) {
      const Value *base = p->getPointerOperand();
      auto GIt = gepRanges.find(p);
      Range r = (GIt != gepRanges.end())
                    ? GIt->second
                    : processGEP(base, p->idx_begin(), p->idx_end());

      DepNode *baseNode = getNode(base);
      if (r == Range(Zero, Zero))
        baseNode->coalesce(N);
      DepNode::addEdge(N, baseNode, r);
      NumEdges++;
    } else if (const BitCastInst *p = dyn_cast<BitCastInst>(V)) {
      const Value *base = p->getOperand(0);
      DepNode *baseNode = getNode(base);
      baseNode->coalesce(N);
      DepNode::addEdge(N, baseNode, Range(Zero, Zero));
      NumEdges++;
    } else if (const SExtInst *p = dyn_cast<SExtInst>(V)) {
      const Value *base = p->getOperand(0);
      DepNode *baseNode = getNode(base);
      baseNode->coalesce(N);
      DepNode::addEdge(N, baseNode, Range(Zero, Zero));
      NumEdges++;
    } else if (const ZExtInst *p = dyn_cast<ZExtInst>(V)) {
      const Value *base = p->getOperand(0);
      DepNode *baseNode = getNode(base);
      baseNode->coalesce(N);
      DepNode::addEdge(N, baseNode, Range(Zero, Zero));
      NumEdges++;
    } else if (const PHINode *p = dyn_cast<PHINode>(V)) {
      for (unsigned int j = 0; j < p->getNumIncomingValues(); j++) {
        const Value *base = p->getIncomingValue(j);
        DepNode::addEdge(N, getNode(base), Range(Zero, Zero));
        NumEdges++;
      }
    } else if (const GEPOperator *p = dyn_cast<GEPOperator>(V)) {
      const Value *base = p->getPointerOperand();
      Range r = processGEP(base, p->idx_begin(), p->idx_end());

      DepNode::addEdge(N, getNode(base), r);
      NumEdges++;
    } else if (const ConstantExpr *p = dyn_cast<ConstantExpr>(V)) {
      if (p->getOpcode() == Instruction::BitCast) {
        const Value *base = p->getOperand(0);
        DepNode *baseNode = getNode(base);
        baseNode->coalesce(N);
        DepNode::addEdge(N, baseNode, Range(Zero, Zero));
        NumEdges++;
      }
    }
  }
}

void StrictRelations::collectTypes() {
  for (auto &KV : nodes) {
    const Value *V = KV.first;
    DepNode *N = KV.second;
    if (isa<Argument>(V)) {
      N->arg = true;
    } else if (isa<GlobalVariable>(V)) {
      N->global = true;
      N->alloca = true;
    } else if (isa<AllocaInst>(V)) {
      N->alloca = true;
    } else if (const CallInst *p = dyn_cast<CallInst>(V)) {
      Function *CF = p->getCalledFunction();
      if (CF) {
        if (specMgr_.isAllocator(CF))
          N->alloca = true;
        else
          N->call = true;
      } else {
        N->unk = true;
      }
    } else if (isa<ConstantPointerNull>(V) || isa<Function>(V)) {
      N->alloca = true;
    } else if (const ConstantExpr *p = dyn_cast<ConstantExpr>(V)) {
      if (p->getOpcode() != Instruction::BitCast)
        N->unk = true;
    }
  }
}

void StrictRelations::propagateTypes() {
  std::vector<DepNode *> args;
  std::vector<DepNode *> globals;
  std::vector<DepNode *> unks;
  std::vector<DepNode *> allocas;
  for (auto &KV : nodes) {
    DepNode *N = KV.second;
    if (N->arg)
      args.push_back(N);
    if (N->global)
      globals.push_back(N);
    if (N->unk)
      unks.push_back(N);
    if (N->alloca)
      allocas.push_back(N);
  }
  unsigned stamp = 1;
  propagateArgs(args, stamp++);
  propagateGlobals(globals, stamp++);
  propagateUnks(unks, stamp++);
  unsigned allocIdx = 0;
  for (auto *i : allocas) {
    propagateAlloca(i, allocIdx, stamp++);
    ++allocIdx;
  }
}

template <class VisitFn>
static void forEachDerivedNode(const std::vector<StrictRelations::DepNode *> &seeds,
                               unsigned stamp, VisitFn visit) {
  std::vector<StrictRelations::DepNode *> to_visit;
  to_visit.reserve(seeds.size());
  for (auto *i : seeds) {
    if (i->visitStamp != stamp) {
      i->visitStamp = stamp;
      to_visit.push_back(i);
    }
  }
  while (!to_visit.empty()) {
    StrictRelations::DepNode *current = to_visit.back();
    to_visit.pop_back();
    if (!visit(current))
      continue;
    for (auto *e : current->outedges) {
      StrictRelations::DepNode *pred = e->in;
      if (pred->visitStamp != stamp) {
        pred->visitStamp = stamp;
        to_visit.push_back(pred);
      }
    }
  }
}

void StrictRelations::propagateArgs(const std::vector<DepNode *> &args,
                                    unsigned stamp) {
  forEachDerivedNode(args, stamp, [](DepNode *current) {
    if (current->call)
      return false;
    current->arg = true;
    return true;
  });
}

void StrictRelations::propagateGlobals(const std::vector<DepNode *> &globals,
                                       unsigned stamp) {
  forEachDerivedNode(globals, stamp, [](DepNode *current) {
    current->global = true;
    return true;
  });
}

void StrictRelations::propagateUnks(const std::vector<DepNode *> &unks,
                                    unsigned stamp) {
  forEachDerivedNode(unks, stamp, [](DepNode *current) {
    current->unk = true;
    return true;
  });
}

void StrictRelations::propagateAlloca(DepNode *alloca, unsigned allocIdx,
                                      unsigned stamp) {
  std::vector<DepNode *> to_visit;
  alloca->visitStamp = stamp;
  to_visit.push_back(alloca);
  while (!to_visit.empty()) {
    DepNode *current = to_visit.back();
    to_visit.pop_back();
    current->locs.set(allocIdx);

    for (auto *i : current->outedges) {
      DepNode *pred = i->in;
      if (pred->visitStamp != stamp) {
        pred->visitStamp = stamp;
        to_visit.push_back(pred);
      }
    }
  }
}

void StrictRelations::DepNode::computePathToRoot() {
  if (local_computed)
    return;

  SmallVector<DepNode *, 16> chain;
  SmallPtrSet<DepNode *, 16> inChain;
  DepNode *cur = this;

  while (true) {
    if (cur->local_computed)
      break;
    if (!inChain.insert(cur).second) {
      // Found a cycle starting at `cur` inside `chain`.
      size_t cycleStart = 0;
      while (cycleStart < chain.size() && chain[cycleStart] != cur)
        ++cycleStart;

      DepNode *maxNode = nullptr;
      for (size_t k = cycleStart; k < chain.size(); ++k) {
        if (maxNode < chain[k])
          maxNode = chain[k];
      }
      for (size_t k = cycleStart; k < chain.size(); ++k) {
        chain[k]->local_root = maxNode;
        chain[k]->in_cycle = true;
        chain[k]->local_depth = 0;
        chain[k]->local_computed = true;
      }
      // Unwind any tail leading into the cycle.
      for (size_t k = cycleStart; k-- > 0;) {
        chain[k]->local_root = maxNode;
        chain[k]->in_cycle = true;
        chain[k]->local_depth = 0;
        chain[k]->local_computed = true;
      }
      return;
    }

    chain.push_back(cur);
    if (cur->inedges.size() == 1) {
      DepEdge *addr = cur->inedges[0];
      cur->local_parent = addr->out;
      cur->local_edge_range = addr->range;
      cur = addr->out;
    } else {
      cur->local_root = cur;
      cur->local_parent = nullptr;
      cur->in_cycle = false;
      cur->local_depth = 0;
      cur->local_computed = true;
      chain.pop_back();
      break;
    }
  }

  for (size_t k = chain.size(); k-- > 0;) {
    DepNode *node = chain[k];
    DepNode *parent = node->local_parent;
    node->local_root = parent->local_root;
    node->in_cycle = parent->in_cycle;
    node->local_depth = parent->in_cycle ? 0 : (parent->local_depth + 1);
    node->local_computed = true;
  }
}

////////////////////////////////////////////////////////////////////////////////
// WorkListEngine definitions

void WorkListEngine::solve() {
  for (const Constraint *c : constraints) {
    if (!c->inWorklist) {
      worklist.push(c);
      c->inWorklist = true;
    }
  }

  while (!worklist.empty()) {
    const Constraint *c = worklist.front();
    worklist.pop();
    c->inWorklist = false;
    DEBUG_WITH_TYPE("worklist", errs() << "=> ");
    DEBUG_WITH_TYPE("worklist", c->print(errs()));
    c->resolve();
    NumResolve++;
  }
}

void WorkListEngine::add(const Constraint *C) {
  constraints.push_back(C);
}

WorkListEngine::~WorkListEngine() {
  for (const Constraint *c : constraints)
    delete c;
}

void WorkListEngine::printConstraints(raw_ostream &OS) {
  OS << "Constraints:\n";
  OS << "-------------------------------------------------\n";
  for (const Constraint *c : constraints)
    c->print(OS);
  OS << "-------------------------------------------------\n";
}

void WorkListEngine::push(const Constraint *C) {
  if (!C->inWorklist) {
    worklist.push(C);
    C->inWorklist = true;
  }
}

////////////////////////////////////////////////////////////////////////////////
// Constraints definitions

// LT(x) U= {y}
void insertLT(StrictRelations::Variable *x, StrictRelations::Variable *y,
              StrictRelations::VariableSet &changed) {
  if (!x->LT.count(y) && x != y) {
    x->LT.insert(y);
    changed.insert(x);
    if (!y->GT.count(x)) {
      y->GT.insert(x);
      changed.insert(y);
    }
  }
}

// GT(x) U= {y}
void insertGT(StrictRelations::Variable *x, StrictRelations::Variable *y,
              StrictRelations::VariableSet &changed) {
  if (!x->GT.count(y) && x != y) {
    x->GT.insert(y);
    changed.insert(x);
    if (!y->LT.count(x)) {
      y->LT.insert(x);
      changed.insert(y);
    }
  }
}

// LT(x) U= LT(y)
void unionLT(StrictRelations::Variable *x, StrictRelations::Variable *y,
             StrictRelations::VariableSet &changed) {
  if (x == y)
    return;
  SparseBitVector<> fresh =
      StrictRelations::VariableSet::difference(y->LT, x->LT);
  fresh.reset(x->LT.bitOf(x));
  for (unsigned bit : fresh) {
    auto *i = x->LT.fromBit(bit);
    x->LT.insert(i);
    changed.insert(x);
    if (!i->GT.count(x)) {
      i->GT.insert(x);
      changed.insert(i);
    }
  }
}

// GT(x) U= GT(y)
void unionGT(StrictRelations::Variable *x, StrictRelations::Variable *y,
             StrictRelations::VariableSet &changed) {
  if (x == y)
    return;
  SparseBitVector<> fresh =
      StrictRelations::VariableSet::difference(y->GT, x->GT);
  fresh.reset(x->GT.bitOf(x));
  for (unsigned bit : fresh) {
    auto *i = x->GT.fromBit(bit);
    x->GT.insert(i);
    changed.insert(x);
    if (!i->LT.count(x)) {
      i->LT.insert(x);
      changed.insert(i);
    }
  }
}

void LT::resolve() const {
  StrictRelations::VariableSet changed;

  // LT(y) U= LT(x) U {x}
  unionLT(right, left, changed);
  insertLT(right, left, changed);

  // GT(x) U= GT(y) U {y}
  unionGT(left, right, changed);
  insertGT(left, right, changed);

  for (auto *c : changed) {
    DEBUG_WITH_TYPE("worklist", c->printStrictRelations(errs()));
    for (auto *i : c->constraints)
      if (i != this)
        engine->push(i);
  }
}

void LE::resolve() const {
  StrictRelations::VariableSet changed;

  unionLT(right, left, changed);
  unionGT(left, right, changed);

  for (auto *c : changed) {
    DEBUG_WITH_TYPE("worklist", c->printStrictRelations(errs()));
    for (auto *i : c->constraints)
      if (i != this)
        engine->push(i);
  }
}

void REQ::resolve() const {
  StrictRelations::VariableSet changed;
  unionLT(left, right, changed);
  unionLT(right, left, changed);
  unionGT(left, right, changed);
  unionGT(right, left, changed);

  for (auto *c : changed) {
    DEBUG_WITH_TYPE("worklist", c->printStrictRelations(errs()));
    for (auto *i : c->constraints)
      if (i != this)
        engine->push(i);
  }
}

void EQ::resolve() const {
  StrictRelations::VariableSet changed;
  unionLT(left, right, changed);
  unionGT(left, right, changed);

  for (auto *c : changed) {
    DEBUG_WITH_TYPE("worklist", c->printStrictRelations(errs()));
    for (auto *i : c->constraints)
      if (i != this)
        engine->push(i);
  }
}

void PHI::resolve() const {
  StrictRelations::VariableSet changed;
  StrictRelations::Variable *leftRep = left->findMustAliasRep();

  bool gu = false, gd = false;
  for (auto *i : operands) {
    for (auto *j : leftRep->mustaliasMembers) {
      if (i->LT.count(j)) {
        gu = true;
        break;
      }
    }
    if (gu)
      break;
  }

  for (auto *i : operands) {
    for (auto *j : leftRep->mustaliasMembers) {
      if (i->GT.count(j)) {
        gd = true;
        break;
      }
    }
    if (gd)
      break;
  }

  StrictRelations::VariableSet ULT, UGT;

  if (gu && !gd) {
    auto i = operands.begin();
    if (i != operands.end()) {
      do {
        ULT = (*i)->LT;
        ++i;
      } while (ULT.count(left) && i != operands.end());
      for (auto e = operands.end(); i != e; ++i)
        if (!(*i)->LT.count(left))
          ULT.intersectWith((*i)->LT);
    }
  } else {
    auto i = operands.begin();
    if (i != operands.end()) {
      ULT = (*i)->LT;
      ++i;
      for (auto e = operands.end(); i != e; ++i)
        ULT.intersectWith((*i)->LT);
    }
  }

  if (!gu && gd) {
    auto i = operands.begin();
    if (i != operands.end()) {
      do {
        UGT = (*i)->GT;
        ++i;
      } while (UGT.count(left) && i != operands.end());
      for (auto e = operands.end(); i != e; ++i)
        if (!(*i)->GT.count(left))
          UGT.intersectWith((*i)->GT);
    }
  } else {
    auto i = operands.begin();
    if (i != operands.end()) {
      UGT = (*i)->GT;
      ++i;
      for (auto e = operands.end(); i != e; ++i)
        UGT.intersectWith((*i)->GT);
    }
  }

  for (auto *m : leftRep->mustaliasMembers) {
    ULT.erase(m);
    UGT.erase(m);
  }

  SparseBitVector<> freshLT =
      StrictRelations::VariableSet::difference(ULT, left->LT);
  for (unsigned bit : freshLT) {
    auto *v = left->LT.fromBit(bit);
    left->LT.insert(v);
    changed.insert(left);
    if (!v->GT.count(left)) {
      v->GT.insert(left);
      changed.insert(v);
    }
  }

  SparseBitVector<> freshGT =
      StrictRelations::VariableSet::difference(UGT, left->GT);
  for (unsigned bit : freshGT) {
    auto *v = left->GT.fromBit(bit);
    left->GT.insert(v);
    changed.insert(left);
    if (!v->LT.count(left)) {
      v->LT.insert(left);
      changed.insert(v);
    }
  }

  for (auto *c : changed) {
    DEBUG_WITH_TYPE("worklist", c->printStrictRelations(errs()));
    for (auto *i : c->constraints)
      if (i != this)
        engine->push(i);
  }
}

void LT::print(raw_ostream &OS) const {
  if (!left->v->hasName())
    OS << *(left->v);
  else
    OS << left->v->getName();
  OS << " < ";
  if (!right->v->hasName())
    OS << *(right->v);
  else
    OS << right->v->getName();
  OS << "\n";
}
void LE::print(raw_ostream &OS) const {
  if (!left->v->hasName())
    OS << *(left->v);
  else
    OS << left->v->getName();
  OS << " <= ";
  if (!right->v->hasName())
    OS << *(right->v);
  else
    OS << right->v->getName();
  OS << "\n";
}
void REQ::print(raw_ostream &OS) const {
  if (!left->v->hasName())
    OS << *(left->v);
  else
    OS << left->v->getName();
  OS << " == ";
  if (!right->v->hasName())
    OS << *(right->v);
  else
    OS << right->v->getName();
  OS << "\n";
}
void EQ::print(raw_ostream &OS) const {
  if (!left->v->hasName())
    OS << *(left->v);
  else
    OS << left->v->getName();
  OS << " = ";
  if (right->v->getValueName() == NULL)
    OS << *(right->v);
  else
    OS << right->v->getName();
  OS << "\n";
}
void PHI::print(raw_ostream &OS) const {
  if (left->v->getValueName() == NULL)
    OS << *(left->v);
  else
    OS << left->v->getName();
  OS << " = o| ";
  for (auto *i : operands) {
    if (!i->v->hasName())
      OS << *(i->v);
    else
      OS << i->v->getName();
    OS << "; ";
  }
  OS << "\n";
}

void StrictRelations::Variable::coalesce(StrictRelations::Variable *other) {
  Variable *r1 = findMustAliasRep();
  Variable *r2 = other->findMustAliasRep();
  if (r1 == r2)
    return;
  if (r1->mustaliasMembers.size() < r2->mustaliasMembers.size())
    std::swap(r1, r2);
  r2->mustaliasRep = r1;
  r1->mustaliasMembers.append(r2->mustaliasMembers.begin(),
                              r2->mustaliasMembers.end());
  r2->mustaliasMembers.clear();
}

void StrictRelations::Variable::printStrictRelations(raw_ostream &OS) {
  if (!v->hasName())
    OS << *(v);
  else
    OS << v->getName();
  OS << "\nLT: {";
  if (LT.empty())
    OS << "E";
  for (auto *j : LT) {
    if (!j->v->hasName())
      OS << *(j->v);
    else
      OS << j->v->getName();
    OS << "; ";
  }
  OS << "}\nGT: {";
  if (GT.empty())
    OS << "E";
  for (auto *j : GT) {
    if (!j->v->hasName())
      OS << *(j->v);
    else
      OS << j->v->getName();
    OS << "; ";
  }
  OS << "}\n";
}
