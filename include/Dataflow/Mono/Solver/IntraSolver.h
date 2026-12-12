#pragma once

#include "llvm/ADT/BitVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/Support/raw_ostream.h"

#include "Dataflow/ControlFlow/IntraCFG.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Support/MonoDebug.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mono {

template <typename AnalysisTypesT> class IntraMonoSolver {
public:
  using ProblemTy = IntraMonoProblem<AnalysisTypesT>;
  using n_t = typename AnalysisTypesT::n_t;
  using mono_container_t = typename AnalysisTypesT::mono_container_t;
  using CFGTy = typename AnalysisTypesT::c_t;

  explicit IntraMonoSolver(ProblemTy &Problem)
      : Problem(Problem), CFG(selectCFG()) {
    MissingResultFallback = this->Problem.bottom();
  }

  void setDebugConfig(const DebugConfig &Config) { DebugCfg = Config; }

  const DebugConfig &getDebugConfig() const { return DebugCfg; }

  const SolverStatistics &getStatistics() const { return Stats; }

  /**
   * @brief Set the widening threshold (L1 fix)
   *
   * When a node has been re-processed more than this many times, the solver
   * calls Problem.widen(OldOut, NewOut) instead of using NewOut directly.
   * This guarantees termination for analyses over infinite-height lattices
   * (e.g., interval analysis) provided the widen() implementation is correct.
   *
   * Set to 0 to disable widening entirely (default behaviour for analyses
   * over finite-height lattices that converge without widening).
   *
   * Typical values: 1–5.  Lower values converge faster but may be less
   * precise; higher values are more precise but may take longer to converge.
   *
   * @param Threshold Number of re-processings before widening kicks in
   */
  void setWideningThreshold(unsigned Threshold) {
    WideningThreshold = Threshold;
  }

  unsigned getWideningThreshold() const { return WideningThreshold; }

  void solve() {
    resetStateForSolve();
    auto start_time = std::chrono::steady_clock::now();

    MONO_TRACE_WORKLIST(llvm::outs(), DebugCfg,
                        "Starting IntraMonoSolver::solve()");

    initialize();

    auto init_end_time = std::chrono::steady_clock::now();
    Stats.initialization_time =
        std::chrono::duration_cast<std::chrono::microseconds>(init_end_time -
                                                              start_time);

    auto solve_start_time = std::chrono::steady_clock::now();

    const uint32_t NumNodes = static_cast<uint32_t>(NodeByRank.size());
    if (NumNodes > 0) {
      llvm::BitVector Active(NumNodes, true);
      size_t ActiveCount = NumNodes;
      std::vector<unsigned> NodeIterCountVec;
      if (WideningThreshold > 0u) {
        NodeIterCountVec.assign(NumNodes, 0u);
      }

      int Cur = Active.find_first();
      while (Cur >= 0) {
        while (Cur >= 0) {
          const uint32_t U = static_cast<uint32_t>(Cur);
          Stats.record_worklist_size(ActiveCount);
          Stats.iterations++;

          if (DebugCfg.is_enabled(DebugLevel::Debug) &&
              Stats.iterations <= DebugCfg.max_iterations_log) {
            llvm::outs() << "[WORKLIST] Iteration " << Stats.iterations
                         << ", size=" << ActiveCount << "\n";
          }

          Active.reset(Cur);
          --ActiveCount;
          Stats.worklist_total_pops++;
          Stats.nodes_processed++;

          n_t Node = NodeByRank[U];
          MONO_TRACE_WORKLIST(llvm::outs(), DebugCfg,
                              "Processing node: " << Node);

          const uint32_t PStart = PredOffsets[U];
          const uint32_t PEnd = PredOffsets[U + 1];
          const bool IsSeed = HasSeed.test(U);
          bool InChanged = false;

          if (!IsSeed && (PEnd - PStart) == 1u) {
            const uint32_t P = Preds[PStart];
            if (HasOut.test(P)) {
              Stats.merge_operations++;
              Stats.stabilization_checks++;
              if (!Problem.equal(OutState[P], InState[U])) {
                InState[U] = OutState[P];
                InChanged = true;
              }
            } else {
              Stats.stabilization_checks++;
            }
          } else {
            uint32_t ReadyPreds = 0u;
            uint32_t FirstReadyPred = UINT32_MAX;
            for (uint32_t PI = PStart; PI < PEnd; ++PI) {
              const uint32_t P = Preds[PI];
              if (HasOut.test(P)) {
                ++ReadyPreds;
                if (FirstReadyPred == UINT32_MAX) {
                  FirstReadyPred = P;
                }
              }
            }
            Stats.merge_operations += ReadyPreds;

            if (!IsSeed && ReadyPreds == 0u) {
              Stats.stabilization_checks++;
            } else if (!IsSeed && ReadyPreds == 1u) {
              Stats.stabilization_checks++;
              if (!Problem.equal(OutState[FirstReadyPred], InState[U])) {
                InState[U] = OutState[FirstReadyPred];
                InChanged = true;
              }
            } else {
              mono_container_t NewIn;
              bool HasContrib = false;
              if (IsSeed) {
                NewIn = SeedByRank.find(U)->second;
                HasContrib = true;
              }
              if (ReadyPreds > 0u) {
                for (uint32_t PI = PStart; PI < PEnd; ++PI) {
                  const uint32_t P = Preds[PI];
                  if (!HasOut.test(P)) {
                    continue;
                  }
                  if (!HasContrib) {
                    NewIn = OutState[P];
                    HasContrib = true;
                  } else {
                    NewIn = Problem.join(NewIn, OutState[P]);
                  }
                }
              }
              Stats.stabilization_checks++;
              if (HasContrib && !Problem.equal(NewIn, InState[U])) {
                InState[U] = std::move(NewIn);
                InChanged = true;
              }
            }
          }

          const bool WasComputed = HasOut.test(U);
          if (!WasComputed || InChanged || WideningThreshold > 0u) {
            Stats.flow_function_calls++;
            auto NewOut = Problem.normalFlow(Node, InState[U]);

            if (WideningThreshold > 0u) {
              unsigned &Count = NodeIterCountVec[U];
              ++Count;
              if (Count > WideningThreshold && WasComputed) {
                NewOut = Problem.widen(OutState[U], NewOut);
              }
            }

            const bool OutChanged =
                !WasComputed || !Problem.equal(NewOut, OutState[U]);
            if (OutChanged) {
              MONO_TRACE_FACTS(llvm::outs(), DebugCfg,
                               "Facts changed at " << Node);
              OutState[U] = std::move(NewOut);
              HasOut.set(U);

              for (uint32_t SI = SuccOffsets[U], SE = SuccOffsets[U + 1];
                   SI < SE; ++SI) {
                const uint32_t S = Succs[SI];
                if (!Active.test(S)) {
                  Active.set(S);
                  ++ActiveCount;
                }
              }
            }
          }

          Cur = Active.find_next(Cur);
        }
        Cur = Active.find_first();
      }

      AnalysisIn.reserve(NumNodes);
      AnalysisOut.reserve(NumNodes);
      for (uint32_t U = 0; U < NumNodes; ++U) {
        AnalysisIn.emplace(NodeByRank[U], std::move(InState[U]));
        if (HasOut.test(U)) {
          AnalysisOut.emplace(NodeByRank[U], std::move(OutState[U]));
        }
      }

      InState.clear();
      OutState.clear();
      HasOut.clear();
      HasSeed.clear();
      SeedByRank.clear();
    }

    // AnalysisIn and AnalysisOut are both fully populated above.
    // No extra normalFlow pass needed (that was bug #2).

    auto solve_end_time = std::chrono::steady_clock::now();
    Stats.solving_time = std::chrono::duration_cast<std::chrono::microseconds>(
        solve_end_time - solve_start_time);
    Stats.total_time = std::chrono::duration_cast<std::chrono::microseconds>(
        solve_end_time - start_time);

    MONO_TRACE_WORKLIST(llvm::outs(), DebugCfg,
                        "IntraMonoSolver finished after " << Stats.iterations
                                                          << " iterations");

    if (DebugCfg.collect_statistics) {
      Stats.dump(llvm::outs());
    }
  }

  const mono_container_t &getResultsAt(n_t Stmt) const {
    return getInResultsAt(Stmt);
  }

  const mono_container_t &getInResultsAt(n_t Stmt) const {
    auto It = AnalysisIn.find(Stmt);
    if (It != AnalysisIn.end()) {
      return It->second;
    }
    return MissingResultFallback;
  }

  const mono_container_t &getOutResultsAt(n_t Stmt) const {
    auto It = AnalysisOut.find(Stmt);
    if (It != AnalysisOut.end()) {
      return It->second;
    }
    return MissingResultFallback;
  }

  const std::unordered_map<n_t, mono_container_t> &getInResults() const {
    return AnalysisIn;
  }

  const std::unordered_map<n_t, mono_container_t> &getOutResults() const {
    return AnalysisOut;
  }

  void dumpResults(llvm::raw_ostream &OS = llvm::outs()) const {
    OS << "\n================ IntraMonoSolver results ================\n";
    if (AnalysisIn.empty()) {
      OS << "No results computed!\n";
      return;
    }
    std::vector<std::pair<n_t, mono_container_t>> Cells;
    Cells.reserve(AnalysisIn.size());
    Cells.insert(Cells.end(), AnalysisIn.begin(), AnalysisIn.end());
    std::sort(Cells.begin(), Cells.end(), [](const auto &Lhs, const auto &Rhs) {
      return Lhs.first < Rhs.first;
    });
    for (const auto &Cell : Cells) {
      n_t Node = Cell.first;
      const auto &Facts = Cell.second;
      OS << "Instruction: ";
      if (Node != nullptr) {
        OS << *Node;
      } else {
        OS << "<null>";
      }
      OS << "\nFacts: ";
      if (Facts.empty()) {
        OS << "EMPTY\n";
      } else {
        Problem.printContainer(OS, Facts);
        OS << "\n";
      }
    }
  }

  void emitTextReport(llvm::raw_ostream & /*OS*/ = llvm::outs()) const {}
  void emitGraphicalReport(llvm::raw_ostream & /*OS*/ = llvm::outs()) const {}

private:
  const ::dataflow::controlflow::IntraCFG *selectCFG() {
    if (auto *Provided = Problem.getCFG()) {
      return Provided;
    }
    // Use a per-instance CFG instead of a static singleton.
    // The static singleton was shared across all IntraMonoSolver instances,
    // causing data races when multiple solvers ran concurrently and stale
    // state when the same solver was reused across different functions.
    return &PerInstanceCFG;
  }

  void resetStateForSolve() {
    AnalysisIn.clear();
    AnalysisOut.clear();
    NodeByRank.clear();
    PredOffsets.clear();
    Preds.clear();
    SuccOffsets.clear();
    Succs.clear();
    InState.clear();
    OutState.clear();
    HasOut.clear();
    HasSeed.clear();
    SeedByRank.clear();
    MissingResultFallback = Problem.bottom();
    Stats = SolverStatistics{};
  }

  void initialize() {
    const auto Dir = Problem.direction();
    std::vector<llvm::Function *> EntryFunctions = Problem.getEntryPoints();
    std::vector<llvm::Function *> OrderedFunctions;
    std::unordered_set<llvm::Function *> SeenFunctions;

    std::vector<n_t> RawNodes;
    std::unordered_map<n_t, uint32_t> RawIndex;
    auto InternNode = [&](n_t Node) -> uint32_t {
      if (Node == nullptr) {
        return UINT32_MAX;
      }
      auto Res =
          RawIndex.emplace(Node, static_cast<uint32_t>(RawNodes.size()));
      if (Res.second) {
        RawNodes.push_back(Node);
      }
      return Res.first->second;
    };

    auto AddFunction = [&](llvm::Function *F) {
      if (F == nullptr || F->isDeclaration() ||
          !SeenFunctions.insert(F).second) {
        return;
      }
      OrderedFunctions.push_back(F);
      auto Insts = CFG->getAllInstructionsOf(F);
      RawNodes.reserve(RawNodes.size() + Insts.size());
      RawIndex.reserve(RawIndex.size() + Insts.size());
      for (auto *Inst : Insts) {
        InternNode(Inst);
      }
    };

    for (auto *Function : EntryFunctions) {
      AddFunction(Function);
    }

    auto Seeds = Problem.initialSeeds();
    for (const auto &Entry : Seeds) {
      auto *BB = Entry.first ? Entry.first->getParent() : nullptr;
      auto *F = BB ? BB->getParent() : nullptr;
      AddFunction(F);
    }

    if (RawNodes.empty()) {
      return;
    }

    std::vector<std::vector<uint32_t>> RawSuccs;
    std::vector<std::vector<uint32_t>> RawPreds;
    size_t TotalSuccEdges = 0;
    size_t TotalPredEdges = 0;

    for (size_t I = 0; I < RawNodes.size(); ++I) {
      if (I >= RawSuccs.size()) {
        RawSuccs.resize(RawNodes.size());
        RawPreds.resize(RawNodes.size());
      }
      n_t Node = RawNodes[I];
      for (auto *Succ : CFG->getSuccsOf(Node, Dir)) {
        uint32_t SIdx = InternNode(Succ);
        if (SIdx != UINT32_MAX) {
          RawSuccs[I].push_back(SIdx);
          ++TotalSuccEdges;
        }
      }
      for (auto *Pred : CFG->getPredsOf(Node, Dir)) {
        uint32_t PIdx = InternNode(Pred);
        if (PIdx != UINT32_MAX) {
          RawPreds[I].push_back(PIdx);
          ++TotalPredEdges;
        }
      }
    }
    const uint32_t NumNodes = static_cast<uint32_t>(RawNodes.size());
    RawSuccs.resize(NumNodes);
    RawPreds.resize(NumNodes);

    std::vector<uint8_t> RawHasSeed(NumNodes, 0);
    std::vector<mono_container_t> RawSeedVals(NumNodes);
    for (const auto &Entry : Seeds) {
      auto *SeedInst = Entry.first;
      if (SeedInst == nullptr) {
        continue;
      }
      auto *BB = SeedInst->getParent();
      auto *F = BB ? BB->getParent() : nullptr;
      if (F == nullptr || F->isDeclaration()) {
        continue;
      }
      auto It = RawIndex.find(SeedInst);
      if (It != RawIndex.end()) {
        RawHasSeed[It->second] = 1;
        RawSeedVals[It->second] = Entry.second;
      }
    }

    std::vector<uint8_t> Visited(NumNodes, 0);
    std::vector<uint32_t> PostOrder;
    PostOrder.reserve(NumNodes);
    std::vector<std::pair<uint32_t, size_t>> DfsStack;

    auto RunDFS = [&](uint32_t StartIdx) {
      if (StartIdx >= NumNodes || Visited[StartIdx]) {
        return;
      }
      Visited[StartIdx] = 1;
      DfsStack.emplace_back(StartIdx, 0);
      while (!DfsStack.empty()) {
        auto &Top = DfsStack.back();
        const uint32_t U = Top.first;
        const auto &SuccList = RawSuccs[U];
        if (Top.second < SuccList.size()) {
          const uint32_t V =
              SuccList[SuccList.size() - 1u - Top.second];
          ++Top.second;
          if (!Visited[V]) {
            Visited[V] = 1;
            DfsStack.emplace_back(V, 0);
          }
        } else {
          PostOrder.push_back(U);
          DfsStack.pop_back();
        }
      }
    };

    for (auto *F : OrderedFunctions) {
      for (auto *Start : CFG->getStartPointsOf(F, Dir)) {
        auto It = RawIndex.find(Start);
        if (It != RawIndex.end()) {
          RunDFS(It->second);
        }
      }
    }
    for (uint32_t I = 0; I < NumNodes; ++I) {
      if (RawHasSeed[I] && !Visited[I]) {
        RunDFS(I);
      }
    }
    for (uint32_t I = 0; I < NumNodes; ++I) {
      if (!Visited[I]) {
        RunDFS(I);
      }
    }

    std::vector<uint32_t> RawToRpo(NumNodes, 0);
    NodeByRank.resize(NumNodes);
    for (uint32_t R = 0; R < NumNodes; ++R) {
      const uint32_t RawIdx = PostOrder[NumNodes - 1u - R];
      RawToRpo[RawIdx] = R;
      NodeByRank[R] = RawNodes[RawIdx];
    }

    PredOffsets.assign(NumNodes + 1u, 0u);
    SuccOffsets.assign(NumNodes + 1u, 0u);
    Preds.resize(TotalPredEdges);
    Succs.resize(TotalSuccEdges);

    uint32_t PredCursor = 0;
    uint32_t SuccCursor = 0;
    for (uint32_t R = 0; R < NumNodes; ++R) {
      const uint32_t RawIdx = PostOrder[NumNodes - 1u - R];
      PredOffsets[R] = PredCursor;
      for (uint32_t P : RawPreds[RawIdx]) {
        Preds[PredCursor++] = RawToRpo[P];
      }
      SuccOffsets[R] = SuccCursor;
      for (uint32_t S : RawSuccs[RawIdx]) {
        Succs[SuccCursor++] = RawToRpo[S];
      }
    }
    PredOffsets[NumNodes] = PredCursor;
    SuccOffsets[NumNodes] = SuccCursor;

    InState.resize(NumNodes, MissingResultFallback);
    OutState.resize(NumNodes);
    HasOut.resize(NumNodes, false);
    HasSeed.resize(NumNodes, false);
    for (uint32_t I = 0; I < NumNodes; ++I) {
      if (RawHasSeed[I]) {
        const uint32_t R = RawToRpo[I];
        HasSeed.set(R);
        SeedByRank.emplace(R, RawSeedVals[I]);
        InState[R] = std::move(RawSeedVals[I]);
      }
    }
  }

  ProblemTy &Problem;
  /// Per-instance CFG (replaces the static singleton).
  ::dataflow::controlflow::LLVMIntraCFG PerInstanceCFG;
  const ::dataflow::controlflow::IntraCFG *CFG;
  std::vector<n_t> NodeByRank;
  std::vector<uint32_t> PredOffsets;
  std::vector<uint32_t> Preds;
  std::vector<uint32_t> SuccOffsets;
  std::vector<uint32_t> Succs;
  std::vector<mono_container_t> InState;
  std::vector<mono_container_t> OutState;
  llvm::BitVector HasOut;
  llvm::BitVector HasSeed;
  std::unordered_map<uint32_t, mono_container_t> SeedByRank;
  std::unordered_map<n_t, mono_container_t> AnalysisIn;
  std::unordered_map<n_t, mono_container_t> AnalysisOut;
  mono_container_t MissingResultFallback{};
  DebugConfig DebugCfg;
  SolverStatistics Stats;
  unsigned WideningThreshold = 0u;
};

template <typename Problem>
using IntraMonoSolver_P =
    IntraMonoSolver<typename Problem::ProblemAnalysisTypes>;

} // namespace mono

