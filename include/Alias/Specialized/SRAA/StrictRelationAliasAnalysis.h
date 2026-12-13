#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SparseBitVector.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/Passes.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Infrastructure/Spec/AliasSpecManager.h"
#include "Alias/Specialized/SRAA/RangeAnalysis.h"

#include <iterator>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using InterProceduralRACousot = InterProceduralRA<Cousot>;

namespace {

////////////////////////////////////////////////////////////////////////////////
// Representation of types as sequences of primitive values (now bits!)
class Primitives {
public:
  // Memoized primitive layout / primitive count per Type.  Both caches are
  // keyed by Type* so lookups are O(1) (they used to be linear scans).
  // The layout cache is node-based so that references returned by
  // getPrimitiveLayout stay valid while further layouts are computed.
  std::unordered_map<Type *, std::vector<int>> PrimitiveLayouts;
  llvm::DenseMap<Type *, int> NumPrimitives;
  const std::vector<int> &getPrimitiveLayout(Type *type);
  int getNumPrimitives(Type *type);
  llvm::Type *getTypeInside(Type *type, int i);
  int getSumBehind(const std::vector<int> &v, unsigned int i);
};
////////////////////////////////////////////////////////////////////////////////

// Forward declarations
class WorkListEngine;
class Constraint;

void *global_variable_translator;

template <class V> class BitVectorPositionTranslator {
  // Position of every value (one hash lookup per query) and the inverse
  // mapping as a dense vector (positions are handed out consecutively).
  llvm::DenseMap<V, unsigned> v_to_i;
  std::vector<V> i_to_v;

public:
  bool addValue(V v) {
    auto r = v_to_i.try_emplace(v, (unsigned)i_to_v.size());
    if (r.second)
      i_to_v.push_back(v);
    return r.second;
  }

  unsigned getPosition(V v) {
    auto r = v_to_i.try_emplace(v, (unsigned)i_to_v.size());
    if (r.second)
      i_to_v.push_back(v);
    return r.first->second;
  }

  V getValue(unsigned i) {
    if (i < i_to_v.size())
      return i_to_v[i];
    return NULL;
  }
};

class StrictRelations : public ModulePass,
                        public AAResultBase<StrictRelations> {

public:
  ~StrictRelations();
  static char ID; // Class identification, replacement for typeinfo
  StrictRelations() : ModulePass(ID), AAResultBase<StrictRelations>() {}

  /// getAdjustedAnalysisPointer - This method is used when a pass implements
  /// an analysis interface through multiple inheritance.  If needed, it
  /// should override this to adjust the this pointer as needed for the
  /// specified pass info.
  virtual void *getAdjustedAnalysisPointer(AnalysisID PI) override {
    return this;
  }

  struct Variable;

  class VariableSet {
    friend class VariableSetIterator;

    BitVectorPositionTranslator<Variable *> *trans;
    SparseBitVector<> set;
    unsigned int size;

    class VariableSetIterator {
      SparseBitVector<>::iterator it;
      VariableSet *owner;

    public:
      // Preincrement.
      inline VariableSetIterator &operator++() {
        ++it;
        return *this;
      }

      // Postincrement.
      inline VariableSetIterator operator++(int) {
        VariableSetIterator tmp = *this;
        ++*this;
        return tmp;
      }

      // Return the current set bit number.
      Variable *operator*() const { return owner->trans->getValue(*it); }

      bool operator==(const VariableSetIterator &RHS) const {
        return it == RHS.it;
      }

      bool operator!=(const VariableSetIterator &RHS) const {
        return it != RHS.it;
      }

      VariableSetIterator() = delete;

      VariableSetIterator(SparseBitVector<>::iterator It, VariableSet *Owner)
          : it(It), owner(Owner) {}
    };

  public:
    using iterator = VariableSetIterator;

    void insert(Variable *v) { set.set(trans->getPosition(v)); }
    int count(Variable *v) { return set.test(trans->getPosition(v)) ? 1 : 0; }

    // Bit-vector helpers used by the solver to update a whole set at once
    // instead of going through one hash lookup per element.
    unsigned bitOf(Variable *v) { return trans->getPosition(v); }
    Variable *fromBit(unsigned bit) { return trans->getValue(bit); }
    /// Elements of A that are not in B, as a raw bit vector.
    static SparseBitVector<> difference(const VariableSet &A,
                                        const VariableSet &B) {
      SparseBitVector<> R;
      R.intersectWithComplement(A.set, B.set);
      return R;
    }
    /// this = this ∩ Other.
    void intersectWith(const VariableSet &Other) { set &= Other.set; }

    iterator begin() { return iterator(set.begin(), this); }

    iterator end() { return iterator(set.end(), this); }

    void erase(Variable *v) {
      trans->addValue(v);
      set.reset(trans->getPosition(v));
    }

    VariableSet() {
      trans =
          (BitVectorPositionTranslator<Variable *> *)global_variable_translator;
    }

    bool empty() { return set.empty(); }

    bool intersects(const VariableSet &Other) {
      return set.intersects(Other.set);
    }
  };

  struct Variable {
    const Value *v;
    VariableSet LT;
    VariableSet GT;
    std::unordered_set<Constraint *> constraints;
    Variable(const Value *V) : v(V) {
      mustalias = new std::unordered_set<Variable *>();
      mustalias->insert(this);
    }

    void printStrictRelations(raw_ostream &OS);

    // must alias information
    std::unordered_set<Variable *> *mustalias;
    void coalesce(Variable *);
  };

  // Forward declarations
  struct DepEdge;

  struct DepNode {
    const Value *v;
    std::unordered_set<DepEdge *> inedges;
    std::unordered_set<DepEdge *> outedges;
    // Types
    bool arg;
    bool unk;
    bool global;
    bool alloca;
    bool call;
    // Allocation sites this pointer may derive from, as a bit vector indexed
    // by the allocation-site number handed out in propagateTypes().
    llvm::SparseBitVector<> locs;
    // Epoch stamp used by propagateAlloca() to avoid per-BFS visited sets.
    unsigned visitStamp = 0;

    DepNode(const Value *V) : v(V) {
      arg = false;
      unk = false;
      global = false;
      call = false;
      alloca = false;
      mustalias = new std::unordered_set<DepNode *>();
      mustalias->insert(this);
    }

    static void addEdge(DepNode *in, DepNode *out, Range r) {
      DepEdge *e = new DepEdge(in, out, r);
      in->inedges.insert(e);
      out->outedges.insert(e);
    }
    static void addEdge(DepNode *in, DepNode *out, Range r, const Value *o) {
      DepEdge *e = new DepEdge(in, out, r, o);
      in->inedges.insert(e);
      out->outedges.insert(e);
    }

    // function and structures for the local analysis
    DepNode *local_root;
    std::map<DepNode *, std::pair<int, Range>> path_to_root;
    void getPathToRoot();

    // must alias information
    std::unordered_set<DepNode *> *mustalias;
    void coalesce(DepNode *);
  };

  struct DepEdge {
    DepNode *const in;
    DepNode *const out;
    const Range range;
    const Value *const offset;

    DepEdge(DepNode *In, DepNode *Out, const Range R,
            const Value *Offset = NULL)
        : in(In), out(Out), range(R), offset(Offset) {}

    static void deleteEdge(DepEdge *e) {
      e->in->inedges.erase(e);
      e->out->outedges.erase(e);
      delete e;
    }
  };

  Variable *getVariable(Value *V) {
    if (variables.count(V))
      return variables.at(V);
    else
      return NULL;
  }
  void printAllStrictRelations(raw_ostream &OS);

  InterProceduralRACousot *RA;
  std::unordered_map<const Value *, Variable *> variables;
  std::unordered_map<const Value *, DepNode *> nodes;
  WorkListEngine *wle;
  lotus::alias::AliasSpecManager specMgr_;

  void getAnalysisUsage(AnalysisUsage &AU) const override;

  AliasResult alias(const MemoryLocation &LocA, const MemoryLocation &LocB);
  bool runOnModule(Module &M) override;

private:
  bool aliastest1(const Value *p1, const Value *p2);
  bool aliastest2(const Value *p1, const Value *p2);
  bool aliastest3(const Value *p1, const Value *p2);

  enum CompareResult { L, G, E, N };
  CompareResult compareValues(const Value *, const Value *);
  bool disjointGEPs(const GetElementPtrInst *, const GetElementPtrInst *);

  // Phases
  Range processGEP(const Value *, const Use *, const Use *);
  void collectConstraintsFromModule(Module &M);
  void buildDepGraph(Module &M);
  void collectTypes();
  void propagateTypes();
  void propagateArgs(std::set<DepNode *> &args);
  void propagateGlobals(std::set<DepNode *> &globals);
  void propagateUnks(std::set<DepNode *> &unks);
  void propagateAlloca(DepNode *, unsigned allocIdx, unsigned stamp);

  // Times
  float phase1;
  float phase2;
  float phase3;
  float phases;
  float test1;
  float test2;
  float test3;

  static Primitives P;
};
////////////////////////////////////////////////////////////////////////////////

// Worklist engine declarations
class Constraint;

class WorkListEngine {
public:
  void solve();
  void add(const Constraint *);
  void push(const Constraint *);
  void printConstraints(raw_ostream &OS);
  const std::unordered_map<const Constraint *, bool> &getConstraints() const {
    return constraints;
  }
  int getNumConstraints() { return constraints.size(); }

  // WorkListEngine is in charge of constraint deletion
  ~WorkListEngine();

private:
  std::queue<const Constraint *> worklist;
  std::unordered_map<const Constraint *, bool> constraints;
};

class Constraint {
protected:
  WorkListEngine *engine;

public:
  virtual void resolve() const = 0;
  virtual void print(raw_ostream &OS) const = 0;
  virtual ~Constraint() {}
};

////////////////////////////////////////////////////////////////////////////////
// Constraint types declaration
class LT : public Constraint {
  StrictRelations::Variable *const left, *const right;

public:
  LT(WorkListEngine *W, StrictRelations::Variable *L,
     StrictRelations::Variable *R)
      : left(L), right(R) {
    engine = W;
  };
  void resolve() const override;
  void print(raw_ostream &OS) const override;
};

class LE : public Constraint {
  StrictRelations::Variable *const left, *const right;

public:
  LE(WorkListEngine *W, StrictRelations::Variable *L,
     StrictRelations::Variable *R)
      : left(L), right(R) {
    engine = W;
  };
  void resolve() const override;
  void print(raw_ostream &OS) const override;
};

class REQ : public Constraint {
  StrictRelations::Variable *const left, *const right;

public:
  REQ(WorkListEngine *W, StrictRelations::Variable *L,
      StrictRelations::Variable *R)
      : left(L), right(R) {
    engine = W;
  };
  void resolve() const override;
  void print(raw_ostream &OS) const override;
};

class EQ : public Constraint {
  StrictRelations::Variable *const left, *const right;

public:
  EQ(WorkListEngine *W, StrictRelations::Variable *L,
     StrictRelations::Variable *R)
      : left(L), right(R) {
    engine = W;
  };
  void resolve() const override;
  void print(raw_ostream &OS) const override;
};

class PHI : public Constraint {
  StrictRelations::Variable *const left;
  std::unordered_set<StrictRelations::Variable *> operands;

public:
  PHI(WorkListEngine *W, StrictRelations::Variable *L,
      std::unordered_set<StrictRelations::Variable *> Operands)
      : left(L), operands(Operands) {
    engine = W;
  };
  void resolve() const override;
  void print(raw_ostream &OS) const override;
};

////////////////////////////////////////////////////////////////////////////////

} // namespace
