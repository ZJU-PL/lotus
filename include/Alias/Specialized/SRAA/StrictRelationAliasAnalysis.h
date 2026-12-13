#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/SparseBitVector.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/Passes.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Infrastructure/Spec/AliasSpecManager.h"
#include "Alias/Specialized/SRAA/RangeAnalysis.h"

#include <queue>
#include <unordered_map>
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

    std::vector<Variable *> *idToVar;
    SparseBitVector<> set;

    class VariableSetIterator {
      SparseBitVector<>::iterator it;
      const VariableSet *owner;

    public:
      inline VariableSetIterator &operator++() {
        ++it;
        return *this;
      }

      inline VariableSetIterator operator++(int) {
        VariableSetIterator tmp = *this;
        ++*this;
        return tmp;
      }

      Variable *operator*() const { return (*owner->idToVar)[*it]; }

      bool operator==(const VariableSetIterator &RHS) const {
        return it == RHS.it;
      }

      bool operator!=(const VariableSetIterator &RHS) const {
        return it != RHS.it;
      }

      VariableSetIterator() = delete;

      VariableSetIterator(SparseBitVector<>::iterator It,
                          const VariableSet *Owner)
          : it(It), owner(Owner) {}
    };

  public:
    using iterator = VariableSetIterator;

    void insert(Variable *v);
    int count(const Variable *v) const;
    unsigned bitOf(const Variable *v) const;
    Variable *fromBit(unsigned bit) const { return (*idToVar)[bit]; }

    /// Elements of A that are not in B, as a raw bit vector.
    static SparseBitVector<> difference(const VariableSet &A,
                                        const VariableSet &B) {
      SparseBitVector<> R;
      R.intersectWithComplement(A.set, B.set);
      return R;
    }
    /// this = this ∩ Other.
    void intersectWith(const VariableSet &Other) { set &= Other.set; }
    void intersectWithComplement(const SparseBitVector<> &Other) {
      SparseBitVector<> Diff;
      Diff.intersectWithComplement(set, Other);
      set = std::move(Diff);
    }
    const SparseBitVector<> &raw() const { return set; }

    iterator begin() const { return iterator(set.begin(), this); }
    iterator end() const { return iterator(set.end(), this); }

    void erase(const Variable *v);

    VariableSet();

    bool empty() const { return set.empty(); }

    bool intersects(const VariableSet &Other) const {
      return set.intersects(Other.set);
    }
  };

  struct Variable {
    const Value *v;
    const unsigned id;
    VariableSet LT;
    VariableSet GT;
    llvm::SmallPtrSet<Constraint *, 4> constraints;

    // Must-alias equivalence class (union-find + member list on representative).
    Variable *mustaliasRep;
    llvm::SmallVector<Variable *, 1> mustaliasMembers;

    Variable(const Value *V, unsigned Id)
        : v(V), id(Id), mustaliasRep(this) {
      mustaliasMembers.push_back(this);
    }

    Variable *findMustAliasRep() {
      Variable *R = mustaliasRep;
      while (R->mustaliasRep != R)
        R = R->mustaliasRep;
      Variable *Cur = this;
      while (Cur->mustaliasRep != R) {
        Variable *Next = Cur->mustaliasRep;
        Cur->mustaliasRep = R;
        Cur = Next;
      }
      return R;
    }

    void printStrictRelations(raw_ostream &OS);
    void coalesce(Variable *);
  };

  // Forward declarations
  struct DepEdge;

  struct DepNode {
    const Value *v;
    llvm::SmallVector<DepEdge *, 2> inedges;
    llvm::SmallVector<DepEdge *, 2> outedges;
    // Types
    bool arg = false;
    bool unk = false;
    bool global = false;
    bool alloca = false;
    bool call = false;
    bool in_cycle = false;
    bool local_computed = false;
    // Allocation sites this pointer may derive from, as a bit vector indexed
    // by the allocation-site number handed out in propagateTypes().
    llvm::SparseBitVector<> locs;
    // Epoch stamp used by propagateTypes() to avoid per-BFS visited sets.
    unsigned visitStamp = 0;

    // Local tree information for O(1) root check and depth-aligned LCA walk.
    DepNode *local_root = nullptr;
    DepNode *local_parent = nullptr;
    Range local_edge_range;
    int local_depth = 0;

    // Must-alias union-find (zero heap allocations).
    DepNode *mustaliasRep;
    unsigned mustaliasSize = 1;

    DepNode(const Value *V) : v(V), mustaliasRep(this) {}

    DepNode *findMustAliasRep() {
      DepNode *R = mustaliasRep;
      while (R->mustaliasRep != R)
        R = R->mustaliasRep;
      DepNode *Cur = this;
      while (Cur->mustaliasRep != R) {
        DepNode *Next = Cur->mustaliasRep;
        Cur->mustaliasRep = R;
        Cur = Next;
      }
      return R;
    }

    static void addEdge(DepNode *in, DepNode *out, const Range &r) {
      DepEdge *e = new DepEdge(in, out, r);
      in->inedges.push_back(e);
      out->outedges.push_back(e);
    }
    static void addEdge(DepNode *in, DepNode *out, const Range &r,
                        const Value *o) {
      DepEdge *e = new DepEdge(in, out, r, o);
      in->inedges.push_back(e);
      out->outedges.push_back(e);
    }

    void computePathToRoot();
    void coalesce(DepNode *);
  };

  struct DepEdge {
    DepNode *const in;
    DepNode *const out;
    const Range range;
    const Value *const offset;

    DepEdge(DepNode *In, DepNode *Out, const Range &R,
            const Value *Offset = NULL)
        : in(In), out(Out), range(R), offset(Offset) {}

    static void deleteEdge(DepEdge *e) {
      auto erasePtr = [](llvm::SmallVectorImpl<DepEdge *> &Vec, DepEdge *Target) {
        for (size_t i = 0; i < Vec.size(); ++i) {
          if (Vec[i] == Target) {
            Vec[i] = Vec.back();
            Vec.pop_back();
            return;
          }
        }
      };
      erasePtr(e->in->inedges, e);
      erasePtr(e->out->outedges, e);
      delete e;
    }
  };

  Variable *getVariable(Value *V) {
    auto It = variables.find(V);
    return It != variables.end() ? It->second : NULL;
  }
  void printAllStrictRelations(raw_ostream &OS);

  InterProceduralRACousot *RA = nullptr;
  llvm::DenseMap<const Value *, Variable *> variables;
  std::vector<Variable *> idToVar;
  llvm::DenseMap<const Value *, DepNode *> nodes;
  WorkListEngine *wle = nullptr;
  lotus::alias::AliasSpecManager specMgr_;

  void getAnalysisUsage(AnalysisUsage &AU) const override;

  AliasResult alias(const MemoryLocation &LocA, const MemoryLocation &LocB);
  bool runOnModule(Module &M) override;

private:
  Variable *getOrCreateVar(const Value *V);
  bool aliastest1(DepNode *dp1, DepNode *dp2);
  bool aliastest2(const Value *p1, const Value *p2);
  bool aliastest3(DepNode *dp1, DepNode *dp2);

  enum CompareResult { L, G, E, N };
  CompareResult compareValues(const Value *, const Value *);
  bool disjointGEPs(const GetElementPtrInst *, const GetElementPtrInst *);

  // Phases
  Range processGEP(const Value *, const Use *, const Use *);
  void collectConstraintsFromModule(
      Module &M, llvm::DenseMap<const GetElementPtrInst *, Range> &gepRanges);
  void buildDepGraph(
      Module &M,
      const llvm::DenseMap<const GetElementPtrInst *, Range> &gepRanges);
  void collectTypes();
  void propagateTypes();
  void propagateArgs(const std::vector<DepNode *> &args, unsigned stamp);
  void propagateGlobals(const std::vector<DepNode *> &globals, unsigned stamp);
  void propagateUnks(const std::vector<DepNode *> &unks, unsigned stamp);
  void propagateAlloca(DepNode *, unsigned allocIdx, unsigned stamp);

  // Times
  float phase1 = 0;
  float phase2 = 0;
  float phase3 = 0;
  float phases = 0;
  float test1 = 0;
  float test2 = 0;
  float test3 = 0;

  static Primitives P;
};
////////////////////////////////////////////////////////////////////////////////

class Constraint {
protected:
  WorkListEngine *engine = nullptr;

public:
  mutable bool inWorklist = false;
  virtual void resolve() const = 0;
  virtual void print(raw_ostream &OS) const = 0;
  virtual ~Constraint() {}
};

class WorkListEngine {
public:
  void solve();
  void add(const Constraint *);
  void push(const Constraint *);
  void printConstraints(raw_ostream &OS);
  const std::vector<const Constraint *> &getConstraints() const {
    return constraints;
  }
  int getNumConstraints() const { return static_cast<int>(constraints.size()); }

  // WorkListEngine is in charge of constraint deletion
  ~WorkListEngine();

private:
  std::queue<const Constraint *> worklist;
  std::vector<const Constraint *> constraints;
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
  llvm::SmallVector<StrictRelations::Variable *, 4> operands;

public:
  PHI(WorkListEngine *W, StrictRelations::Variable *L,
      llvm::SmallVector<StrictRelations::Variable *, 4> Operands)
      : left(L), operands(std::move(Operands)) {
    engine = W;
  };
  void resolve() const override;
  void print(raw_ostream &OS) const override;
};

////////////////////////////////////////////////////////////////////////////////

} // namespace
