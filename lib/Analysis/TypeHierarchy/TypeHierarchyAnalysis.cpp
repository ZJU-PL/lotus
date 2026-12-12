#include "Analysis/TypeHierarchy/TypeHierarchyAnalysis.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"

#include "Utils/LLVM/Demangle.h"

#include <sstream>

#include <spdlog/spdlog.h>

/*
   #Background about virtual calls in LLVM#

   To implement virtual functions, C++ uses a special form of late
   binding known as the virtual table (aka vtable). The vtable is a
   lookup table of functions used to resolve function calls
   dynamically.

   First, every class that calls virtual functions (or is derived from
   a class that calls virtual functions) is given its own vtable. This
   vtable is a static array that the compiler sets up at compile
   time. A vtable contains one entry for each virtual function that
   can be called by objects of the class. Each entry in this vtable is
   a function pointer that points to the **most-derived** function
   accessible by that class (e.g., if a method is not implemented by a
   subclass C then C's vtable will have a function pointer to some
   ancestor's vtable).  Actually a vtable contains more than function
   pointers. For instance, it contains also the type name identified
   to the class (called typeinfo).

   Second, the compiler adds a hidden pointer to the base class, which
   we will call _vptr_. Very importantly, vptr is inherited by derived
   classes. vptr is set (automatically) when a class object is created
   so that it points to the virtual table for that class.

   Resources:
    - https://itanium-cxx-abi.github.io/cxx-abi/abi.html
    - https://ww2.ii.uj.edu.pl/~kapela/pn/cpp_vtable.html

   Examples of vtables
   -------------------

   1. For simple inheritance the vtable might look like this:

     class B {
        virtual int f1() = 0;
        virtual int f2(int) = 0;
        virtual int f3() { return 0;}
     };
     class D1: public B { ... }

     ;; vtable for D1
     @_ZTV2D1 = linkonce_odr unnamed_addr constant { [6 x i8*] }
     { [6 x i8*] [
                 ;; zero top-offset
                 i8* null,
                 ;;typeinfo for D1
                 i8* bitcast ({ i8*, i8*, i8* }* @_ZTI2D1 to i8*),
                 ;; D1::~D1()
                 i8* bitcast (void (%class.D1*)* @_ZN2D1D1Ev to i8*),
                 ;; D1::f1()
                 i8* bitcast (i32 (%class.D1*)* @_ZN2D12f1Ev to i8*),
                 ;; D1::f2(int)
                 i8* bitcast (i32 (%class.D1*, i32)* @_ZN2D12f2Ei to i8*),
                 ;; B::f3()
                 i8* bitcast (i32 (%class.B*)* @_ZN1B2f3Ev to i8*)] }

   2. For multiple inheritance the vtable might look like this:

      class A {
         virtual int f() { return 0; }
      };
      class B {
         virtual int f() { return 0; }
      };
      class C: public A, B { ... }

      ;;; vtable for C
      @_ZTV1C = internal unnamed_addr constant { [6 x i8*], [5 x i8*] } {
         [6 x i8*] [i8* null,
                    ;;; typeinfo for C
                    i8* bitcast ({ i8*, i8*, i32, i32, i8*, i32, i8*, i32 }*
   @_ZTI1C to i8*), i8* bitcast (void (%class.C*)* @_ZN1CD1Ev to i8*), i8*
   bitcast (void (%class.C*)* @_ZN1CD0Ev to i8*), i8* bitcast (i32 (%class.C*)*
   @_ZN1C1fEv to i8*), i8* bitcast (i32 (%class.C*)* @_ZN1C1gEv to i8*)],
         ;;; non-virtual thunk methods (for B)
         [5 x i8*] [i8* inttoptr (i32 -4 to i8*),
                    ;;; typeinfo for C
                    i8* bitcast ({ i8*, i8*, i32, i32, i8*, i32, i8*, i32 }*
   @_ZTI1C to i8*), i8* bitcast (void (%class.C*)* @_ZThn4_N1CD1Ev to i8*), i8*
   bitcast (void (%class.C*)* @_ZThn4_N1CD0Ev to i8*), i8* bitcast (i32
   (%class.C*)* @_ZThn4_N1C1gEv to i8*)] }

   In cases of multiple inheritance, the compiler usually puts
   together multiple vtables in one.  Thunk functions are introduced
   by the compiler to do some pointer correction when multiple vtables
   are stored together.


   3. For diamond *virtual* inheritance  the vtable my look like this:
      class A {
         virtual int f() { return 0;}
      };
      class B: virtual public A { ... }
      class C: virtual public A { ... }
      class D: public B, C { ... }

      ;; vtable for D
      @_ZTV1D = internal unnamed_addr constant { [8 x i8*], [8 x i8*] }
             { [8 x i8*] [i8* null,
                          i8* null,
                          i8* null,
                          i8* null,
                          ;;; typeinfo for D
                          i8* bitcast ({ i8*, i8*, i32, i32, i8*, i32, i8*, i32
   }* @_ZTI1D to i8*), i8* bitcast (void (%class.D*)* @_ZN1DD1Ev to i8*), i8*
   bitcast (void (%class.D*)* @_ZN1DD0Ev to i8*), i8* bitcast (i32 (%class.D*)*
   @_ZN1D1fEv to i8*)], [8 x i8*] [i8* inttoptr (i32 -4 to i8*), i8* inttoptr
   (i32 -4 to i8*), i8* inttoptr (i32 -4 to i8*), i8* inttoptr (i32 -4 to i8*),
                          ;; typeinfo for D
                          i8* bitcast ({ i8*, i8*, i32, i32, i8*, i32, i8*, i32
   }* @_ZTI1D to i8*), i8* bitcast (void (%class.D*)* @_ZThn4_N1DD1Ev to i8*),
                          i8* bitcast (void (%class.D*)* @_ZThn4_N1DD0Ev to
   i8*), i8* bitcast (i32 (%class.D*)* @_ZThn4_N1D1fEv to i8*)] }

   #How we resolve virtual calls#

   Assumption: a C++ class is identified in LLVM bitcode as a named
   struct type.

   Initialization:

   1. Build a class hierarchy graph G. Each class in the module is a
      node (see above how we identify a class). We have an edge from
      c1 to c2 if c2 inherits from c1. Currently, the inheritance
      relationship is very weak because it's only based on the LLVM
      subtype relationship. Inheritance implies subtyping but not the
      opposite.

   2. We build a map from a class to its vtable.

      A vtable is identified when the demangled name of a global
      variable starts with "vtable for". A vtable in LLVM is a global
      constant array. We scan each array element and check if it
      contains a function. If yes, that is considered an entry in the
      vtable.

      We also identify the class associated to a vtable. While we scan
      each constant array element, we also check if the demangled name
      of an array element starts with "typeinfo for XXX". If yes, this
      is the typeinfo from the class. From there, we can extract the
      class name string XXX from which we can ask the Module to return
      the type associated to that name. This approach only works if
      the type is a named struct type. It's possible that the class
      associated to the typeinfo is external. In that case, we won't
      able to get from the Module a named struct type.

      Phasar and SVF get the class by inspecting the constructor. They
      identify a constructor as the function where the vptr is
      initialized. The class is obtained from the formal parameter of
      the constructor. We do not do that because when code is
      optimized constructors are inlined.


   For each indirect call we return the set of all possible callees as
   follows:

      First, we try to find the vtable index (i.e., which function is
      being called) using some code pattern. If successful then we
      extract the type of the first actual parameter and check if the
      type is a pointer to a named struct type. If successful, let us
      call this named struct type, the class C. Then, this is what we
      do roughly in pseudocode:

      callees := empty;
      reachable := all reachable classes from C using G;
      foreach c in reachable do:
          f := get(vtable(c), index);
          callees := callees U f;
      return callees;
 */
namespace lotus {

using namespace llvm;

// Helper function to convert LLVM values/types to string for logging
static std::string llvmToString(const Value *V) {
  std::string str;
  raw_string_ostream rso(str);
  rso << *V;
  return rso.str();
}

static std::string llvmToString(const Type *T) {
  std::string str;
  raw_string_ostream rso(str);
  rso << *T;
  return rso.str();
}

class TypeHierarchyAnalysis_Impl {
public:
  using function_vector_t = TypeHierarchyAnalysis::function_vector_t;

  TypeHierarchyAnalysis_Impl(Module &Module)
      : m_module(Module), m_num_graph_nodes(0), m_num_graph_edges(0),
        m_num_graph_closed_edges(0), m_num_potential_vtables(0),
        m_num_vtables(0), m_num_potential_virtual_calls(0),
        m_num_resolved_virtual_calls(0) {}

  ~TypeHierarchyAnalysis_Impl() = default;

  void calculate(void);

  bool isVCallResolved(const llvm::CallBase &CS) const;

  const function_vector_t &getVCallCallees(const llvm::CallBase &CS) const;

  void printVtables(raw_ostream &o) const;

  void printClassHierarchy(raw_ostream &o) const;

  void printStats(raw_ostream &o) const;

private:
  using graph_t =
      DenseMap<const StructType *, SmallDenseSet<const StructType *, 16>>;
  using vtable_t = SmallVector<Function *, 16>;
  using vtable_map_t = DenseMap<const StructType *, vtable_t>;
  using resolution_table_t = DenseMap<const Instruction *, function_vector_t>;

  Module &m_module;
  // -- class hierarchy graph (CHG)
  graph_t m_graph;
  // -- vtables
  vtable_map_t m_vtables;
  // -- remember resolved callsites that look like virtual calls
  DenseSet<const Instruction *> m_resolved_virtual_calls;
  // -- map a callsite to the set of all possible callees if the
  // -- callsite is a virtual call.
  resolution_table_t m_resolution_table;

  // some counters for stats
  unsigned m_num_graph_nodes;
  unsigned m_num_graph_edges;
  unsigned m_num_graph_closed_edges;
  unsigned m_num_potential_vtables;
  unsigned m_num_vtables;
  unsigned m_num_potential_virtual_calls;
  unsigned m_num_resolved_virtual_calls;

  void buildCHG(void);

  void buildVtables(void);

  void closureCHG();

  bool hasVtable(const StructType *ty) const;

  vtable_t &getVtable(const StructType *ty);

  const vtable_t &getVtable(const StructType *ty) const;

  void addCHGEdge(const StructType *src, const StructType *dest,
                  graph_t &graph);

  bool hasCHGEdge(const StructType *src, const StructType *dest,
                  graph_t &graph) const;

  void addCandidateFunction(const StructType *type, unsigned vtable_index,
                            const FunctionType *callsite_type,
                            SmallSet<Function *, 16> &out) const;

  // it's not const because it updates some counters for stats
  bool resolveVirtualCall(const CallBase &CB, function_vector_t &out);

  static int getVtableIndex(const CallBase &CB);

  static bool matchVirtualSignature(const llvm::FunctionType *type_call,
                                    const llvm::FunctionType *type_candidate);
};

bool TypeHierarchyAnalysis_Impl::hasVtable(const StructType *ty) const {
  return m_vtables.find(ty) != m_vtables.end();
}

TypeHierarchyAnalysis_Impl::vtable_t &
TypeHierarchyAnalysis_Impl::getVtable(const StructType *ty) {
  assert(hasVtable(ty));
  auto it = m_vtables.find(ty);
  return it->second;
}

const TypeHierarchyAnalysis_Impl::vtable_t &
TypeHierarchyAnalysis_Impl::getVtable(const StructType *ty) const {
  assert(hasVtable(ty));
  auto it = m_vtables.find(ty);
  return it->second;
}

void TypeHierarchyAnalysis_Impl::addCHGEdge(const StructType *src,
                                            const StructType *dest,
                                            graph_t &g) {
  g[src].insert(dest);
}

bool TypeHierarchyAnalysis_Impl::hasCHGEdge(const StructType *src,
                                            const StructType *dest,
                                            graph_t &g) const {
  auto it = g.find(src);
  if (it == g.end()) {
    return false;
  } else {
    return (it->second.count(dest));
  }
}

int TypeHierarchyAnalysis_Impl::getVtableIndex(const CallBase &CB) {
  /*
    Assume the virtual call looks exactly like this:

     %33 = getelementptr inbounds i32 (%class.B*)*, i32 (%class.B*)** %32, i64 2
     %34 = load i32 (%class.B*)*, i32 (%class.B*)** %33, align 8
     %35 = call i32 %34(%class.B* %30)

   */
  if (const LoadInst *LI =
          dyn_cast<LoadInst>(CB.getCalledOperand()->stripPointerCasts())) {
    if (const GEPOperator *GEP = dyn_cast<GEPOperator>(
            LI->getPointerOperand()->stripPointerCasts())) {
      if (GEP->getNumIndices() != 1)
        return -1;
      if (ConstantInt *CI = dyn_cast<ConstantInt>(GEP->getOperand(1))) {
        return CI->getZExtValue();
      }
    }
  }
  return -1;
}

// Transitive closure of CHG via Tarjan SCC + reverse-topological BitVector DP.
void TypeHierarchyAnalysis_Impl::closureCHG(void) {
  const size_t num_nodes = m_graph.size();
  if (num_nodes == 0) {
    return;
  }

  std::vector<const StructType *> nodes;
  nodes.reserve(num_nodes);
  DenseMap<const StructType *, unsigned> node_to_id;
  node_to_id.reserve(num_nodes);
  for (const auto &kv : m_graph) {
    node_to_id[kv.first] = static_cast<unsigned>(nodes.size());
    nodes.push_back(kv.first);
  }

  std::vector<SmallVector<unsigned, 4>> adj(num_nodes);
  for (unsigned u = 0; u < num_nodes; ++u) {
    const auto &succs = m_graph[nodes[u]];
    adj[u].reserve(succs.size());
    for (const StructType *dst : succs) {
      auto it = node_to_id.find(dst);
      if (it != node_to_id.end()) {
        adj[u].push_back(it->second);
      }
    }
  }

  // Iterative Tarjan SCC; emits components in reverse topological order.
  std::vector<int> index(num_nodes, -1);
  std::vector<int> lowlink(num_nodes, 0);
  std::vector<uint8_t> on_stack(num_nodes, 0);
  std::vector<unsigned> tarjan_stack;
  tarjan_stack.reserve(num_nodes);
  std::vector<int> comp(num_nodes, -1);
  std::vector<SmallVector<unsigned, 4>> sccs;
  std::vector<std::pair<unsigned, size_t>> dfs_stack;
  dfs_stack.reserve(num_nodes);
  int next_index = 0;

  for (unsigned start = 0; start < num_nodes; ++start) {
    if (index[start] != -1) {
      continue;
    }
    index[start] = lowlink[start] = next_index++;
    tarjan_stack.push_back(start);
    on_stack[start] = 1;
    dfs_stack.push_back({start, 0});

    while (!dfs_stack.empty()) {
      unsigned u = dfs_stack.back().first;
      size_t &edge_idx = dfs_stack.back().second;
      if (edge_idx < adj[u].size()) {
        unsigned v = adj[u][edge_idx++];
        if (index[v] == -1) {
          index[v] = lowlink[v] = next_index++;
          tarjan_stack.push_back(v);
          on_stack[v] = 1;
          dfs_stack.push_back({v, 0});
        } else if (on_stack[v]) {
          lowlink[u] = std::min(lowlink[u], index[v]);
        }
      } else {
        if (lowlink[u] == index[u]) {
          int cid = static_cast<int>(sccs.size());
          sccs.emplace_back();
          auto &members = sccs.back();
          while (true) {
            unsigned w = tarjan_stack.back();
            tarjan_stack.pop_back();
            on_stack[w] = 0;
            comp[w] = cid;
            members.push_back(w);
            if (w == u) {
              break;
            }
          }
        }
        dfs_stack.pop_back();
        if (!dfs_stack.empty()) {
          unsigned parent = dfs_stack.back().first;
          lowlink[parent] = std::min(lowlink[parent], lowlink[u]);
        }
      }
    }
  }

  // Compute non-empty path reachability per SCC in reverse topological order.
  const size_t num_sccs = sccs.size();
  std::vector<BitVector> scc_reach(num_sccs, BitVector(num_nodes, false));
  for (size_t c = 0; c < num_sccs; ++c) {
    BitVector &reach = scc_reach[c];
    const auto &members = sccs[c];
    if (members.size() > 1) {
      for (unsigned u : members) {
        reach.set(u);
      }
    }
    for (unsigned u : members) {
      for (unsigned v : adj[u]) {
        reach.set(v);
        int cv = comp[v];
        if (cv != static_cast<int>(c)) {
          reach |= scc_reach[cv];
        }
      }
    }
  }

  graph_t closed_g;
  closed_g.reserve(num_nodes);
  for (unsigned i = 0; i < num_nodes; ++i) {
    const BitVector &reach = scc_reach[comp[i]];
    auto &dst_set = closed_g[nodes[i]];
    for (int j : reach.set_bits()) {
      dst_set.insert(nodes[j]);
      m_num_graph_closed_edges++;
    }
  }
  std::swap(m_graph, closed_g);
}

void TypeHierarchyAnalysis_Impl::buildCHG(void) {
  auto struct_types = m_module.getIdentifiedStructTypes();
  m_graph.reserve(struct_types.size());
  for (auto *st : struct_types) {
    m_graph.try_emplace(st);
    m_num_graph_nodes++;
  }
  for (auto *st : struct_types) {
    for (auto *sub_ty : st->subtypes()) {
      if (const StructType *sub_st_ty = dyn_cast<const StructType>(sub_ty)) {
        addCHGEdge(sub_st_ty, st, m_graph);
        m_num_graph_edges++;
      }
    }
  }
}

void TypeHierarchyAnalysis_Impl::buildVtables(void) {

  const static StringRef vtable_for_str = "vtable for ";
  const static StringRef typeinfo_for_str = "typeinfo for ";
  const static StringRef pure_virtual_str = "__cxa_pure_virtual";

  for (auto &gv : m_module.globals()) {

    // Vtables are constant global variables with initializers
    if (!isa<Constant>(gv) || !gv.hasInitializer()) {
      continue;
    }

    StringRef gv_name = gv.getName();
    if (!gv_name.startswith("_ZTV") && !gv_name.startswith(vtable_for_str)) {
      if (!gv_name.startswith("_Z") && !gv_name.startswith("?")) {
        continue;
      }
      std::string demangled_gv_name = DemangleUtils::demangle(gv_name.str());
      if (demangled_gv_name.empty() ||
          !StringRef(demangled_gv_name).startswith(vtable_for_str)) {
        continue;
      }
    }

    // We inspect the global initializer and try to figure if it
    // contains a vtable. If yes, we extract typeinfo and functions
    // from the vtable.
    Constant *gv_initializer = gv.getInitializer();
    for (unsigned i = 0, e = gv_initializer->getNumOperands(); i < e; ++i) {
      if (ConstantArray *CA =
              dyn_cast<ConstantArray>(gv_initializer->getAggregateElement(i))) {
        m_num_potential_vtables++;

        StructType *class_typeinfo = nullptr;
        vtable_t vtable;
        vtable.reserve(CA->getNumOperands());
        for (unsigned j = 0; j < CA->getNumOperands(); ++j) {
          if (ConstantExpr *CE =
                  dyn_cast<ConstantExpr>(CA->getAggregateElement(j))) {
            if (CE->isCast()) {
              Value *op0 = CE->getOperand(0);
              if (Function *VF = dyn_cast<Function>(op0)) {
                if (VF->getName() == pure_virtual_str) {
                  vtable.push_back(nullptr);
                } else {
                  vtable.push_back(VF);
                }
                continue;
              }
              if (op0->hasName()) {
                StringRef op_name = op0->getName();
                if (op_name.startswith("_ZTI") ||
                    op_name.startswith(typeinfo_for_str) ||
                    op_name.startswith("_Z")) {
                  std::string demangled_typeinfo =
                      DemangleUtils::demangle(op_name.str());
                  StringRef demangled_name(demangled_typeinfo);
                  if (demangled_name.consume_front(typeinfo_for_str)) {
                    StructType *old_class_typeinfo = class_typeinfo;
                    std::string class_name = demangled_name.str();
                    class_typeinfo = StructType::getTypeByName(
                        m_module.getContext(), "class." + class_name);
                    if (!class_typeinfo) {
                      class_typeinfo = StructType::getTypeByName(
                          m_module.getContext(), "struct." + class_name);
                    }
                    if (!class_typeinfo) {
                      class_typeinfo = StructType::getTypeByName(
                          m_module.getContext(), class_name);
                    }

                    if (old_class_typeinfo && class_typeinfo &&
                        old_class_typeinfo != class_typeinfo) {
                      SPDLOG_ERROR("Found a vtable with two different "
                                   "typeinfo: {} and {}",
                                   llvmToString(old_class_typeinfo),
                                   llvmToString(class_typeinfo));
                      llvm_unreachable(nullptr);
                    } else if (old_class_typeinfo && !class_typeinfo) {
                      class_typeinfo = old_class_typeinfo;
                    }
                  }
                }
              }
            }
          }
        }

        if (class_typeinfo) {
          m_vtables.insert({class_typeinfo, std::move(vtable)});
          m_num_vtables++;
        } else if (spdlog::should_log(spdlog::level::warn)) {
          std::string ca_str = llvmToString(CA);
          SPDLOG_WARN("We found something that looks a vtable but we couldn't "
                      "find typeinfo: {}",
                      ca_str);
        }
      }
    }
  } // end outer loop
}

void TypeHierarchyAnalysis_Impl::calculate(void) {
  m_graph.clear();
  m_vtables.clear();
  m_resolved_virtual_calls.clear();
  m_resolution_table.clear();
  m_num_graph_nodes = 0;
  m_num_graph_edges = 0;
  m_num_graph_closed_edges = 0;
  m_num_potential_vtables = 0;
  m_num_vtables = 0;
  m_num_potential_virtual_calls = 0;
  m_num_resolved_virtual_calls = 0;

  buildCHG();
  buildVtables();
  closureCHG();

  for (auto &F : m_module) {
    for (auto &I : instructions(F)) {
      if (!isa<CallInst>(I) && !isa<InvokeInst>(I))
        continue;
      auto &CB = cast<CallBase>(I);
      function_vector_t callees;
      if (resolveVirtualCall(CB, callees) && !callees.empty()) {
        m_resolved_virtual_calls.insert(&CB);
        m_resolution_table.try_emplace(&CB, std::move(callees));
      }
    }
  }
}

// In general, type_call and type_candidate are different because of the first
// argument.
bool TypeHierarchyAnalysis_Impl::matchVirtualSignature(
    const llvm::FunctionType *type_call,
    const llvm::FunctionType *type_candidate) {
  if (type_call->getNumParams() >= 1 &&
      type_call->getNumParams() == type_candidate->getNumParams() &&
      type_call->getReturnType() == type_candidate->getReturnType()) {
    // We skip the first argument
    for (unsigned int i = 1, e = type_call->getNumParams(); i < e; ++i) {
      if (type_call->getParamType(i) != type_candidate->getParamType(i)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

void TypeHierarchyAnalysis_Impl::addCandidateFunction(
    const StructType *type, unsigned vtable_index,
    const FunctionType *callsite_type, SmallSet<Function *, 16> &out) const {
  auto it = m_vtables.find(type);
  if (it != m_vtables.end()) {
    const vtable_t &callees = it->second;
    if (vtable_index < callees.size()) {
      if (Function *callee = callees[vtable_index]) {
        if (matchVirtualSignature(callsite_type, callee->getFunctionType())) {
          out.insert(callee);
        } else if (spdlog::should_log(spdlog::level::err)) {
          SPDLOG_ERROR("Did not match {} and {}", llvmToString(callsite_type),
                       llvmToString(callee->getFunctionType()));
        }
      }
    } else if (spdlog::should_log(spdlog::level::debug)) {
      SPDLOG_DEBUG("Skipping vtable candidate {}: slot {} is out of bounds",
                   type->getName().str(), vtable_index);
    }
  }
}

// Return the type of the first actual parameter if the call looks
// virtual. (temporary for stats)
bool mayBeVirtualCall(const CallBase &CB) {

  // if not indirect call then we bail out ...
  if (CB.getCalledFunction()) {
    return false;
  }

  // If the callee is not a pointer to a function then we bail out ...
  if (!CB.getCalledOperand()->getType()->isPointerTy()) {
    return false;
  }

  const FunctionType *CB_type = dyn_cast<FunctionType>(
      CB.getCalledOperand()->getType()->getPointerElementType());
  if (!CB_type) {
    return false;
  }
  // Assume the first argument of CB is this, otherwise we bail out ...
  if (CB.arg_empty())
    return false;
  const Value *this_ = CB.getArgOperand(0);
  if (this_->getType()->isPointerTy()) {
    if (const StructType *this_type =
            dyn_cast<StructType>(this_->getType()->getPointerElementType())) {
      return true;
    }
  }
  return false;
}

bool TypeHierarchyAnalysis_Impl::resolveVirtualCall(const CallBase &CB,
                                                    function_vector_t &out) {

  // if not indirect call then we bail out ...
  if (CB.getCalledFunction()) {
    return false;
  }

  // If the callee is not a pointer to a function then we bail out ...
  if (!CB.getCalledOperand()->getType()->isPointerTy()) {
    return false;
  }

  const FunctionType *CB_type = dyn_cast<FunctionType>(
      CB.getCalledOperand()->getType()->getPointerElementType());
  if (!CB_type) {
    return false;
  }
  // Assume the first argument of CS is this, otherwise we bail out ...
  if (CB.arg_empty())
    return false;
  const Value *this_ = CB.getArgOperand(0);
  if (this_->getType()->isPointerTy()) {
    if (const StructType *this_type =
            dyn_cast<StructType>(this_->getType()->getPointerElementType())) {

      m_num_potential_virtual_calls++;

      int vtable_index = getVtableIndex(CB);
      if (vtable_index < 0) {
        if (spdlog::should_log(spdlog::level::warn)) {
          std::string cb_str = llvmToString(&CB);
          SPDLOG_WARN("Cannot find vtable index for indirect call:\n {}",
                      cb_str);
        }
        return false;
      }

      // use a set to avoid duplicates. The same function can be in
      // multiple vtables.
      SmallSet<Function *, 16> out_set;
      auto it = m_graph.find(this_type);
      if (it != m_graph.end()) {
        // Add all possible candidates from reachable types in the
        // class hierarchy graph.
        auto &reachable_types = it->second;
        for (const StructType *type : reachable_types) {
          addCandidateFunction(type, vtable_index, CB_type, out_set);
        }
      }

      // We need to add also this_type. If this_type defines the
      // method as pure virtual then the method won't be added since
      // we won't find an internal function in the LLVM module.
      addCandidateFunction(this_type, vtable_index, CB_type, out_set);

      std::copy(out_set.begin(), out_set.end(), std::back_inserter(out));

      if (!out.empty()) {
        m_num_resolved_virtual_calls++;
      }
      return !out.empty();
    }
  }

  if (spdlog::should_log(spdlog::level::warn)) {
    std::string cb_str = llvmToString(&CB);
    SPDLOG_WARN(
        "Cannot resolve virtual call {} because first argument is not "
        "StructType\n",
        cb_str);
  }

  return false;
}

void TypeHierarchyAnalysis_Impl::printVtables(raw_ostream &o) const {
  for (auto &kv : m_vtables) {
    const StructType *class_ty = kv.first;
    auto const &funs = kv.second;
    o << DemangleUtils::demangle(class_ty->getName().str()) << ":\n";
    for (unsigned i = 0, e = funs.size(); i < e; ++i) {
      if (funs[i]) {
        o << "\t" << i << ": " << funs[i]->getName().str() << "   "
          << "DEMANGLED NAME="
          << DemangleUtils::demangle(funs[i]->getName().str())
          << "   TYPE=" << *(funs[i]->getType()) << "\n";
      }
    }
  }
}

void TypeHierarchyAnalysis_Impl::printClassHierarchy(raw_ostream &o) const {
  for (auto &kv : m_graph) {
    const StructType *node = kv.first;
    auto const &succs = kv.second;
    o << DemangleUtils::demangle(node->getName().str()) << " --> "
      << "{";
    for (auto it = succs.begin(), et = succs.end(); it != et;) {
      o << DemangleUtils::demangle(((*it)->getName().str()));
      it++;
      if (it != et) {
        o << ",";
      }
    }
    o << "}\n";
  }
}

bool TypeHierarchyAnalysis_Impl::isVCallResolved(
    const llvm::CallBase &CB) const {
  return m_resolved_virtual_calls.count(&CB) > 0;
}

const TypeHierarchyAnalysis_Impl::function_vector_t &
TypeHierarchyAnalysis_Impl::getVCallCallees(const llvm::CallBase &CB) const {
  static const function_vector_t Empty;
  auto It = m_resolution_table.find(&CB);
  return It == m_resolution_table.end() ? Empty : It->second;
}

void TypeHierarchyAnalysis_Impl::printStats(raw_ostream &o) const {
  o << "=== CHA stats===\n";
  o << "BRUNCH_STAT GRAPH NUMBER NODES " << m_num_graph_nodes << "\n";
  o << "BRUNCH_STAT GRAPH NUMBER EDGES " << m_num_graph_edges << "\n";
  o << "BRUNCH_STAT GRAPH NUMBER CLOSED EDGES " << m_num_graph_closed_edges
    << "\n";
  o << "BRUNCH_STAT POTENTIAL VTABLES " << m_num_potential_vtables << "\n";
  o << "BRUNCH_STAT IDENTIFIED VTABLES " << m_num_vtables << "\n";
  o << "BRUNCH_STAT POTENTIAL VIRTUAL CALLS " << m_num_potential_virtual_calls
    << "\n";
  o << "BRUNCH_STAT RESOLVED VIRTUAL CALLS " << m_num_resolved_virtual_calls
    << "\n";
}

/** TypeHierarchyAnalysis methods **/
TypeHierarchyAnalysis::TypeHierarchyAnalysis(Module &M)
    : m_cha_impl(std::make_unique<TypeHierarchyAnalysis_Impl>(M)) {}

TypeHierarchyAnalysis::~TypeHierarchyAnalysis(void) {}

void TypeHierarchyAnalysis::calculate(void) { m_cha_impl->calculate(); }

bool TypeHierarchyAnalysis::isVCallResolved(const llvm::CallBase &CS) const {
  return m_cha_impl->isVCallResolved(CS);
}

const TypeHierarchyAnalysis::function_vector_t &
TypeHierarchyAnalysis::getVCallCallees(const llvm::CallBase &CS) const {
  return m_cha_impl->getVCallCallees(CS);
}

void TypeHierarchyAnalysis::printClassHierarchy(raw_ostream &o) const {
  m_cha_impl->printClassHierarchy(o);
}

void TypeHierarchyAnalysis::printVtables(raw_ostream &o) const {
  m_cha_impl->printVtables(o);
}

void TypeHierarchyAnalysis::printStats(raw_ostream &o) const {
  m_cha_impl->printStats(o);
}

/** LLVM pass **/
class TypeHierarchyAnalysisPass : public ModulePass {
public:
  static char ID;

  TypeHierarchyAnalysisPass() : ModulePass(ID), m_cha(nullptr) {}

  ~TypeHierarchyAnalysisPass() = default;

  bool runOnModule(Module &M) override {
    m_cha.reset(new TypeHierarchyAnalysis(M));
    m_cha->calculate();

    errs() << "=== Class Hierarchy Graph ===\n";
    m_cha->printClassHierarchy(errs());
    errs() << "\n=== Vtables ===\n";
    m_cha->printVtables(errs());
    errs() << "\n=== Devirtualization===\n";
    for (auto &F : M) {
      for (auto &I : llvm::make_range(inst_begin(&F), inst_end(&F))) {
        if (!isa<CallInst>(&I) && !isa<InvokeInst>(&I))
          continue;
        auto &CS = *dyn_cast<CallBase>(&I);
        if (!m_cha->isVCallResolved(CS)) {
          continue;
        }
        auto const &callees = m_cha->getVCallCallees(CS);
        errs() << "** Found virtual call " << I << "\n";
        if (callees.empty()) {
          errs() << "\tno found callees\n";
        } else {
          errs() << "\tpossible callees:\n";
          for (unsigned i = 0, e = callees.size(); i < e; ++i) {
            const auto *f = callees[i];
            errs() << "\t\t" << DemangleUtils::demangle(f->getName().str())
                   << " " << *(f->getType()) << "\n";
          }
        }
      }
    }

    m_cha->printStats(errs());

    return false;
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesAll();
  }

  const TypeHierarchyAnalysis &getCHA() const { return *m_cha; }

private:
  std::unique_ptr<TypeHierarchyAnalysis> m_cha;
};

char TypeHierarchyAnalysisPass::ID = 0;

llvm::Pass *createTHAPass() { return new TypeHierarchyAnalysisPass(); }

} // end namespace lotus

static llvm::RegisterPass<lotus::TypeHierarchyAnalysisPass>
    X("tha", "Type Hierarchy Analysis", false, false);
