#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumeBundleQueries.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"

#include "Dataflow/APA/Analyses/Intra/NonNull.h"
#include "Dataflow/APA/Core/Problem.h"
#include "Dataflow/APA/LLVM/ForwardProblem.h"
#include "Dataflow/APA/Solver/Intra/IntraSolver.h"
#include "Dataflow/ControlFlow/IntraCFG.h"

#include <limits>
#include <vector>

namespace elimination {
namespace {

struct NonNullAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = NonNullFact;
  using transfer_t = NonNullEdgeTransfer;
  using abstract_domain_t = NonNullDomain;
};

class NonNullProblem : public IntraReducibleEliminationProblem<NonNullAnalysisTypes> {
public:
  explicit NonNullProblem(llvm::Function *F, llvm::AssumptionCache *AC,
                          llvm::DominatorTree *DT)
      : F(F), AC(AC), DT(DT),
        DL(F != nullptr ? &F->getParent()->getDataLayout() : nullptr) {
    buildUniverse();
    this->getAbstractDomain().setUniverse(Universe);
    buildTransferCache();
  }

  std::vector<n_t> nodes() const override {
    ensurePrepared();
    return Nodes;
  }

  n_t entry() const override {
    if (F == nullptr || F->isDeclaration()) {
      return nullptr;
    }
    return &*F->getEntryBlock().begin();
  }

  std::vector<n_t> succs(n_t Node) const override {
    return CFG.getSuccsOf(Node, dataflow::controlflow::FlowDirection::Forward);
  }

  transfer_t edgeTransfer(n_t Src, n_t Dst) const override {
    return NonNullEdgeTransfer{Src, Dst};
  }

  fact_t applyTransfer(const transfer_t &T, const fact_t &In) const override {
    auto *Src = T.Src;
    if (Src == nullptr) {
      return In;
    }

    auto It = Transfers.find(Src);
    if (It == Transfers.end()) {
      return In;
    }

    const auto &Compiled = It->second;
    const auto DomainU = Universe.universe();
    if (In.universe() != DomainU) {
      if (!In.empty()) {
        fact_t Normalized(DomainU);
        Normalized.insert(In.begin(), In.end());
        return applyTransfer(T, Normalized);
      }
      return applyTransfer(T, fact_t(DomainU));
    }

    const auto *Dst = T.Dst;
    bool AddBranch = false;
    if (Compiled.BranchPtrIdx != kInvalidIdx) {
      const bool IsTrueSucc =
          Compiled.BranchTrueBB == (Dst ? Dst->getParent() : nullptr);
      AddBranch = (IsTrueSucc == Compiled.BranchOnTrueBB) &&
                  !In.testIndex(Compiled.BranchPtrIdx);
    }

    bool AddDep = false;
    switch (Compiled.Kind) {
    case CompiledTransfer::DepKind::None:
      break;
    case CompiledTransfer::DepKind::CastOrGEP:
      AddDep =
          In.testIndex(Compiled.Op0Idx) && !In.testIndex(Compiled.DefIdx);
      break;
    case CompiledTransfer::DepKind::Select:
      AddDep = In.testIndex(Compiled.Op0Idx) &&
               In.testIndex(Compiled.Op1Idx) &&
               !In.testIndex(Compiled.DefIdx);
      break;
    case CompiledTransfer::DepKind::Phi:
      if (!In.testIndex(Compiled.DefIdx)) {
        bool AllNonNull = true;
        for (const auto Idx : Compiled.PhiOps) {
          if (!In.testIndex(Idx)) {
            AllNonNull = false;
            break;
          }
        }
        AddDep = AllNonNull;
      }
      break;
    }

    const bool HasStatic = !Compiled.StaticFacts.empty();
    if (!HasStatic && !AddBranch && !AddDep) {
      return In;
    }

    fact_t Out = In;
    if (HasStatic) {
      Out.unionWith(Compiled.StaticFacts);
    }
    if (AddBranch) {
      Out.setIndex(Compiled.BranchPtrIdx);
    }
    if (AddDep) {
      Out.setIndex(Compiled.DefIdx);
    }
    return Out;
  }

  fact_t initialFact() const override {
    fact_t Out = this->getAbstractDomain().empty();
    if (F == nullptr || F->isDeclaration()) {
      return Out;
    }
    for (auto &Arg : F->args()) {
      if (Arg.getType()->isPointerTy() && Arg.hasNonNullAttr()) {
        Out.insert(&Arg);
      }
    }
    return Out;
  }

  // --- IntraReducibleEliminationProblem interface ---

  std::vector<Edge> edges() const override {
    ensurePrepared();
    std::vector<Edge> Result;
    Result.reserve(EdgeCount);
    for (std::size_t I = 0; I < Nodes.size(); ++I) {
      auto *Src = Nodes[I];
      for (auto *Dst : NodeSuccs[I]) {
        Result.push_back({Src, Dst});
      }
    }
    return Result;
  }

  std::vector<n_t> topologicalOrder() const override {
    ensurePrepared();
    const std::size_t N = Nodes.size();
    if (N == 0) {
      return {};
    }
    // Build forward-edge adjacency and in-degree, skipping back edges.
    std::vector<llvm::SmallVector<std::size_t, 2>> Succ(N);
    std::vector<std::size_t> InDeg(N, 0);
    for (std::size_t I = 0; I < N; ++I) {
      auto *Src = Nodes[I];
      for (auto *Dst : NodeSuccs[I]) {
        if (!dominates(Dst, Src)) { // skip back edges
          auto It = NodeIndices.find(Dst);
          if (It != NodeIndices.end()) {
            const std::size_t DstIdx = It->second;
            Succ[I].push_back(DstIdx);
            ++InDeg[DstIdx];
          }
        }
      }
    }
    auto *EntryNode = entry();
    std::vector<std::size_t> Ready;
    Ready.reserve(N);
    auto EntryIt = NodeIndices.find(EntryNode);
    const std::size_t EntryIdx =
        EntryIt != NodeIndices.end() ? EntryIt->second : kInvalidIdx;
    if (EntryIdx != kInvalidIdx) {
      Ready.push_back(EntryIdx);
    }
    for (std::size_t I = 0; I < N; ++I) {
      if (I != EntryIdx && InDeg[I] == 0) {
        Ready.push_back(I);
      }
    }
    std::vector<n_t> Topo;
    Topo.reserve(N);
    std::size_t Head = 0;
    while (Head < Ready.size()) {
      const std::size_t Cur = Ready[Head++];
      Topo.push_back(Nodes[Cur]);
      for (const std::size_t S : Succ[Cur]) {
        if (--InDeg[S] == 0) {
          Ready.push_back(S);
        }
      }
    }
    if (Topo.size() != N) {
      return {}; // cycle detected (irreducible)
    }
    return Topo;
  }

  n_t idom(n_t Node) const override {
    if (Node == nullptr || F == nullptr || F->isDeclaration()) {
      return Node;
    }
    if (Node == entry()) {
      return entry();
    }
    const auto *BB = Node->getParent();
    // Within a block: idom of a non-first instruction is its predecessor.
    if (&BB->front() != Node) {
      return Node->getPrevNode();
    }
    // First instruction of a block: idom is the last instruction of the
    // immediate dominator block.
    auto *EffDT = getDT();
    const auto *DTNode = EffDT->getNode(const_cast<llvm::BasicBlock *>(BB));
    if (DTNode == nullptr || DTNode->getIDom() == nullptr) {
      return entry();
    }
    const auto *IDomBB = DTNode->getIDom()->getBlock();
    if (IDomBB == nullptr) {
      return entry();
    }
    return const_cast<n_t>(IDomBB->getTerminator());
  }

  bool dominates(n_t A, n_t B) const override {
    if (A == nullptr || B == nullptr) {
      return false;
    }
    if (A == B) {
      return true;
    }
    const auto *BBA = A->getParent();
    const auto *BBB = B->getParent();
    if (BBA == BBB) {
      return A->comesBefore(B);
    }
    return getDT()->dominates(BBA, BBB);
  }

private:
  // Return the effective dominator tree: prefer the externally provided one,
  // otherwise lazily compute and cache our own.
  llvm::DominatorTree *getDT() const {
    if (DT != nullptr) {
      return DT;
    }
    if (!OwnedDT) {
      OwnedDT = std::make_unique<llvm::DominatorTree>(*F);
    }
    return OwnedDT.get();
  }

  mutable std::unique_ptr<llvm::DominatorTree> OwnedDT;

private:
  static constexpr std::size_t kInvalidIdx =
      (std::numeric_limits<std::size_t>::max)();

  struct CompiledTransfer {
    enum class DepKind : std::uint8_t { None, CastOrGEP, Select, Phi };

    fact_t StaticFacts;
    llvm::BasicBlock *BranchTrueBB = nullptr;
    std::size_t BranchPtrIdx = kInvalidIdx;
    bool BranchOnTrueBB = false;
    DepKind Kind = DepKind::None;
    std::size_t DefIdx = kInvalidIdx;
    std::size_t Op0Idx = kInvalidIdx;
    std::size_t Op1Idx = kInvalidIdx;
    llvm::SmallVector<std::size_t, 4> PhiOps;
  };

  llvm::Function *F = nullptr;
  llvm::AssumptionCache *AC = nullptr;
  llvm::DominatorTree *DT = nullptr;
  const llvm::DataLayout *DL = nullptr;
  dataflow::controlflow::LLVMIntraCFG CFG;
  mutable bool Prepared = false;
  mutable std::vector<n_t> Nodes;
  mutable llvm::DenseMap<n_t, std::size_t> NodeIndices;
  mutable std::vector<llvm::SmallVector<n_t, 2>> NodeSuccs;
  mutable std::size_t EdgeCount = 0;
  fact_t Universe;
  llvm::DenseMap<n_t, CompiledTransfer> Transfers;

  void buildUniverse() {
    Universe.clear();
    if (F == nullptr || F->isDeclaration()) {
      return;
    }
    for (auto &Arg : F->args()) {
      if (Arg.getType()->isPointerTy()) {
        Universe.internIndex(&Arg);
      }
    }
    for (auto &BB : *F) {
      for (auto &I : BB) {
        if (I.getType()->isPointerTy()) {
          Universe.internIndex(&I);
        }
        for (auto &Op : I.operands()) {
          auto *V = Op.get();
          if (V != nullptr && V->getType()->isPointerTy())
            Universe.internIndex(V);
        }
      }
    }
  }

  void buildTransferCache() {
    if (F == nullptr || F->isDeclaration())
      return;
    const auto Empty = this->getAbstractDomain().empty();
    for (auto &BB : *F) {
      for (auto &I : BB) {
        CompiledTransfer Entry;
        Entry.StaticFacts = Empty;
        addNonNullFromInstruction(&I, Empty, Entry.StaticFacts);
        addNonNullFromAssume(&I, Entry.StaticFacts);
        addNonNullFromAssumeBundles(&I, Entry.StaticFacts);

        if (auto *BI = llvm::dyn_cast<llvm::BranchInst>(&I)) {
          if (BI->isConditional()) {
            if (auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(BI->getCondition())) {
              if (auto *Ptr = getNullCheckedPointer(Cmp)) {
                if (Cmp->getPredicate() == llvm::ICmpInst::ICMP_NE) {
                  const std::size_t Idx = Universe.findIndex(Ptr);
                  if (Idx != fact_t::Universe::npos) {
                    Entry.BranchTrueBB = BI->getSuccessor(0);
                    Entry.BranchPtrIdx = Idx;
                    Entry.BranchOnTrueBB = true;
                  }
                } else if (Cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) {
                  const std::size_t Idx = Universe.findIndex(Ptr);
                  if (Idx != fact_t::Universe::npos) {
                    Entry.BranchTrueBB = BI->getSuccessor(0);
                    Entry.BranchPtrIdx = Idx;
                    Entry.BranchOnTrueBB = false;
                  }
                }
              }
            }
          }
        }

        if (I.getType()->isPointerTy()) {
          const std::size_t DefIdx = Universe.findIndex(&I);
          if (DefIdx != fact_t::Universe::npos) {
            if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
              const std::size_t Op0Idx = Universe.findIndex(Cast->getOperand(0));
              if (Op0Idx != fact_t::Universe::npos) {
                Entry.Kind = CompiledTransfer::DepKind::CastOrGEP;
                Entry.DefIdx = DefIdx;
                Entry.Op0Idx = Op0Idx;
              }
            } else if (auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
              const std::size_t Op0Idx =
                  Universe.findIndex(GEP->getPointerOperand());
              if (Op0Idx != fact_t::Universe::npos) {
                Entry.Kind = CompiledTransfer::DepKind::CastOrGEP;
                Entry.DefIdx = DefIdx;
                Entry.Op0Idx = Op0Idx;
              }
            } else if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
              const std::size_t Op0Idx =
                  Universe.findIndex(Select->getTrueValue());
              const std::size_t Op1Idx =
                  Universe.findIndex(Select->getFalseValue());
              if (Op0Idx != fact_t::Universe::npos &&
                  Op1Idx != fact_t::Universe::npos) {
                Entry.Kind = CompiledTransfer::DepKind::Select;
                Entry.DefIdx = DefIdx;
                Entry.Op0Idx = Op0Idx;
                Entry.Op1Idx = Op1Idx;
              }
            } else if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
              if (Phi->getNumIncomingValues() > 0) {
                bool AllInUniverse = true;
                Entry.PhiOps.reserve(Phi->getNumIncomingValues());
                for (auto &Incoming : Phi->incoming_values()) {
                  const std::size_t OpIdx = Universe.findIndex(Incoming.get());
                  if (OpIdx == fact_t::Universe::npos) {
                    AllInUniverse = false;
                    Entry.PhiOps.clear();
                    break;
                  }
                  Entry.PhiOps.push_back(OpIdx);
                }
                if (AllInUniverse) {
                  Entry.Kind = CompiledTransfer::DepKind::Phi;
                  Entry.DefIdx = DefIdx;
                }
              }
            }
          }
        }

        if (!Entry.StaticFacts.empty() ||
            Entry.BranchPtrIdx != kInvalidIdx ||
            Entry.Kind != CompiledTransfer::DepKind::None) {
          Transfers.try_emplace(&I, std::move(Entry));
        }
      }
    }
  }

  void ensurePrepared() const {
    if (Prepared) {
      return;
    }
    Prepared = true;
    Nodes.clear();
    NodeIndices.clear();
    NodeSuccs.clear();
    EdgeCount = 0;
    if (F == nullptr || F->isDeclaration()) {
      return;
    }

    auto *Entry = entry();
    if (Entry == nullptr) {
      return;
    }

    llvm::DenseMap<n_t, llvm::SmallVector<n_t, 2>> SuccMap;
    std::vector<n_t> Stack;
    Stack.push_back(Entry);
    SuccMap.try_emplace(Entry);
    while (!Stack.empty()) {
      auto *Cur = Stack.back();
      Stack.pop_back();
      auto Succs = CFG.getSuccsOf(Cur, dataflow::controlflow::FlowDirection::Forward);
      llvm::SmallVector<n_t, 2> CachedSuccs(Succs.begin(), Succs.end());
      for (auto *Succ : CachedSuccs) {
        if (SuccMap.try_emplace(Succ).second) {
          Stack.push_back(Succ);
        }
      }
      SuccMap[Cur] = std::move(CachedSuccs);
    }

    Nodes.reserve(SuccMap.size());
    NodeIndices.reserve(SuccMap.size());
    NodeSuccs.reserve(SuccMap.size());
    for (auto *N : CFG.getAllInstructionsOf(F)) {
      auto It = SuccMap.find(N);
      if (It != SuccMap.end()) {
        NodeIndices.try_emplace(N, Nodes.size());
        Nodes.push_back(N);
        EdgeCount += It->second.size();
        NodeSuccs.push_back(std::move(It->second));
      }
    }
  }

  bool isKnownNonNullValue(const llvm::Value *V,
                           const llvm::Instruction *Ctx) const {
    if (V == nullptr || !V->getType()->isPointerTy() || DL == nullptr) {
      return false;
    }
    return llvm::isKnownNonZero(V, *DL, 0, AC, Ctx, DT);
  }

  void addNonNullFromInstruction(llvm::Instruction *Inst, const fact_t &In,
                                 fact_t &Out) const {
    if (Inst == nullptr) {
      return;
    }

    if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(Inst)) {
      Out.insert(Alloca);
    }

    if (Inst->getType()->isPointerTy()) {
      if (isKnownNonNullValue(Inst, Inst)) {
        Out.insert(Inst);
      }

      if (auto *Call = llvm::dyn_cast<llvm::CallBase>(Inst)) {
        if (Call->hasRetAttr(llvm::Attribute::NonNull)) {
          Out.insert(Call);
        }
        addNonNullFromCallAttrs(Call, Out);
      }

      if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(Inst)) {
        auto *Op = Cast->getOperand(0);
        if (In.count(Op)) {
          Out.insert(Cast);
        }
      }

      if (auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(Inst)) {
        auto *Base = GEP->getPointerOperand();
        if (In.count(Base)) {
          Out.insert(GEP);
        }
      }

      if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(Inst)) {
        auto *TVal = Select->getTrueValue();
        auto *FVal = Select->getFalseValue();
        if (In.count(TVal) && In.count(FVal)) {
          Out.insert(Select);
        }
      }

      if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(Inst)) {
        bool AllNonNull = true;
        for (auto &Incoming : Phi->incoming_values()) {
          if (!In.count(Incoming.get())) {
            AllNonNull = false;
            break;
          }
        }
        if (AllNonNull && Phi->getNumIncomingValues() > 0) {
          Out.insert(Phi);
        }
      }
    }

    if (AC != nullptr) {
      addNonNullFromKnowledge(Inst, Out);
      for (auto &Op : Inst->operands()) {
        auto *V = Op.get();
        if (V != nullptr && V->getType()->isPointerTy()) {
          addNonNullFromKnowledge(V, Out, Inst);
        }
      }
    }
  }

  static const llvm::Value *getNullCheckedPointer(const llvm::ICmpInst *Cmp) {
    if (Cmp == nullptr || !Cmp->isEquality()) {
      return nullptr;
    }
    auto *Op0 = Cmp->getOperand(0);
    auto *Op1 = Cmp->getOperand(1);
    if (llvm::isa<llvm::ConstantPointerNull>(Op0)) {
      return Op1;
    }
    if (llvm::isa<llvm::ConstantPointerNull>(Op1)) {
      return Op0;
    }
    return nullptr;
  }

  void addNonNullFromAssume(llvm::Instruction *Src, fact_t &Out) const {
    auto *Call = llvm::dyn_cast<llvm::CallBase>(Src);
    if (Call == nullptr) {
      return;
    }
    if (Call->getIntrinsicID() != llvm::Intrinsic::assume) {
      return;
    }
    if (Call->arg_size() < 1) {
      return;
    }
    auto *Cond = Call->getArgOperand(0);
    auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(Cond);
    if (Cmp == nullptr) {
      return;
    }
    auto *Ptr = getNullCheckedPointer(Cmp);
    if (Ptr == nullptr) {
      return;
    }
    if (Cmp->getPredicate() == llvm::ICmpInst::ICMP_NE) {
      Out.insert(Ptr);
    }
  }

  void addNonNullFromAssumeBundles(llvm::Instruction *Src, fact_t &Out) const {
    // This helper intentionally delegates to ValueTracking knowledge at Src.
    // It does not enumerate assume operand bundles directly.
    if (AC == nullptr || Src == nullptr) {
      return;
    }
    if (Src->getType()->isPointerTy()) {
      addNonNullFromKnowledge(Src, Out);
    }
  }

  void addNonNullFromKnowledge(const llvm::Value *V, fact_t &Out,
                               const llvm::Instruction *Ctx = nullptr) const {
    if (V == nullptr || !V->getType()->isPointerTy()) {
      return;
    }
    if (AC == nullptr) {
      return;
    }
    auto K = llvm::getKnowledgeValidInContext(
        V, {llvm::Attribute::NonNull, llvm::Attribute::Dereferenceable},
        Ctx ? Ctx : llvm::dyn_cast_or_null<llvm::Instruction>(V), DT, AC);
    if (K && (K.AttrKind == llvm::Attribute::NonNull ||
              K.AttrKind == llvm::Attribute::Dereferenceable)) {
      Out.insert(V);
    }
  }

  void addNonNullFromCallAttrs(const llvm::CallBase *Call, fact_t &Out) const {
    if (Call == nullptr) {
      return;
    }
    auto *Callee = Call->getCalledFunction();
    if (Callee == nullptr) {
      return;
    }
    unsigned Idx = 0;
    for (auto &Arg : Call->args()) {
      if (!Arg->getType()->isPointerTy()) {
        ++Idx;
        continue;
      }
      if (Callee->hasParamAttribute(Idx, llvm::Attribute::NonNull) ||
          Callee->hasParamAttribute(Idx, llvm::Attribute::Dereferenceable)) {
        Out.insert(Arg.get());
      }
      ++Idx;
    }
  }
};

} // namespace

NonNullResult runIntraElimNonNull(llvm::Function *F, EliminationOptions Opts) {
  return runIntraElimNonNull(F, nullptr, nullptr, Opts);
}

NonNullResult runIntraElimNonNull(llvm::Function *F, llvm::AssumptionCache *AC,
                                  llvm::DominatorTree *DT,
                                  EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return NonNullResult{};
  }

  NonNullProblem Problem(F, AC, DT);
  IntraEliminationSolver<NonNullAnalysisTypes> Solver(Problem, Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination
