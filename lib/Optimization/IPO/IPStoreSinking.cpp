#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include "IR/ShadowMemSSA/ShadowMemSSA.h"
#include "ShadowMemIPOHelpers.h"

#include <cstdint>
#include <utility>

//===----------------------------------------------------------------------===//
/// @file IPStoreSinking.cpp
/// @brief Inter-procedural Store Sinking pass implementation
///===----------------------------------------------------------------------===//

namespace previrt {
namespace transforms {

using namespace llvm;
using namespace analysis;

static cl::opt<bool> OnlySingletonSink(
    "ip-sink-only-singleton",
    cl::desc("IP Store Sinking: only singleton memory regions"), cl::Hidden,
    cl::init(true));

class IPStoreSinking : public ModulePass {
public:
  static char ID;

  IPStoreSinking() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    if (M.begin() == M.end())
      return false;

    const Function *ShadowStoreFn = M.getFunction("shadow.mem.store");
    if (!ShadowStoreFn || ShadowStoreFn->use_empty())
      return false;

    const bool SingletonOnly = OnlySingletonSink;

    // Collect only BBs containing at least one qualifying (shadow.mem.store,
    // StoreInst) pair with an in-block user.
    SmallPtrSet<BasicBlock *, 16> CandidateBBs;
    SmallPtrSet<Function *, 16> CandidateFuncs;
    for (const User *U : ShadowStoreFn->users()) {
      const auto *CB = dyn_cast<CallBase>(U);
      if (!CB || CB->getCalledFunction() != ShadowStoreFn)
        continue;
      if (!detail::ShadowMemFnTable::matchesSingleton(
              CB, ShadowMemOp::MEM_SSA_STORE, SingletonOnly))
        continue;
      BasicBlock *BB = const_cast<BasicBlock *>(CB->getParent());
      if (CandidateBBs.count(BB))
        continue;
      auto NextIt = std::next(CB->getIterator());
      if (NextIt == BB->end() || !isa<StoreInst>(&*NextIt))
        continue;
      for (const User *SU : CB->users()) {
        if (const auto *UI = dyn_cast<Instruction>(SU)) {
          if (UI->getParent() == BB && UI != CB && UI != &*NextIt) {
            CandidateBBs.insert(BB);
            CandidateFuncs.insert(BB->getParent());
            break;
          }
        }
      }
    }

    if (CandidateBBs.empty())
      return false;

    detail::ShadowMemFnTable Fns(M);
    unsigned NumSunk = 0;

    // Order key {anchorIndex, tieOffset} maintains exact relative instruction
    // ordering across bottom-to-top sinking moves in O(1) without invalidating
    // or recomputing BasicBlock::comesBefore().
    using OrderKey = std::pair<uint32_t, int32_t>;
    DenseMap<const Instruction *, OrderKey> Order;

    auto isBarrier = [&](const Instruction *I) -> bool {
      if (I->isTerminator())
        return true;
      if (!I->mayReadOrWriteMemory())
        return false;
      if (const auto *CB = dyn_cast<CallBase>(I)) {
        if (Fns.isAnyShadowMemFn(CB->getCalledFunction()))
          return false;
      }
      return true;
    };

    for (Function &F : M) {
      if (F.isDeclaration() || !CandidateFuncs.count(&F))
        continue;

      for (BasicBlock &BB : F) {
        if (!CandidateBBs.count(&BB))
          continue;

        Order.clear();
        uint32_t Idx = 0;
        for (const Instruction &I : BB)
          Order[&I] = {Idx++, 0};

        // Single bottom-to-top pass reaches the exact fixed point in
        // O(|BB| + sum(deg(CB))): no store can sink past a later store unless
        // that later store has already settled at its final position.
        Instruction *NextBarrier = nullptr;
        auto It = BB.end();
        while (It != BB.begin()) {
          --It;
          Instruction *I = &*It;

          auto *SI = dyn_cast<StoreInst>(I);
          if (SI && It != BB.begin()) {
            auto PrevIt = std::prev(It);
            if (auto *CB = dyn_cast<CallBase>(&*PrevIt)) {
              if (CB->getCalledFunction() == ShadowStoreFn &&
                  detail::ShadowMemFnTable::matchesSingleton(
                      CB, ShadowMemOp::MEM_SSA_STORE, SingletonOnly)) {
                const OrderKey SIOrder = Order.lookup(SI);
                Instruction *FirstUser = nullptr;
                OrderKey FirstUserOrder{UINT32_MAX, INT32_MAX};

                for (Use &U : CB->uses()) {
                  auto *UI = dyn_cast<Instruction>(U.getUser());
                  if (!UI || UI->getParent() != &BB || UI == CB || UI == SI)
                    continue;
                  const OrderKey UIOrder = Order.lookup(UI);
                  if (UIOrder <= SIOrder)
                    continue;
                  if (!FirstUser || UIOrder < FirstUserOrder) {
                    FirstUser = UI;
                    FirstUserOrder = UIOrder;
                  }
                }

                // Advance reverse cursor past CB before moving (CB, SI).
                It = PrevIt;

                if (FirstUser && std::next(SI->getIterator()) != BB.end() &&
                    &*std::next(SI->getIterator()) != FirstUser) {
                  bool Safe =
                      (NextBarrier == nullptr) ||
                      (FirstUserOrder <= Order.lookup(NextBarrier));
                  if (Safe) {
                    SI->moveBefore(FirstUser);
                    CB->moveBefore(SI);
                    Order[SI] = {FirstUserOrder.first,
                                 FirstUserOrder.second - 1};
                    Order[CB] = {FirstUserOrder.first,
                                 FirstUserOrder.second - 2};
                    ++NumSunk;
                  }
                }

                // Whether SI moved or stayed, SI is now strictly closer than
                // any subsequent barrier for all instructions preceding CB.
                NextBarrier = SI;
                continue;
              }
            }
          }

          if (isBarrier(I))
            NextBarrier = I;
        }
      }
    }

    if (NumSunk > 0) {
      errs() << "IP-Sink: sunk " << NumSunk << " stores\n";
    }
    return NumSunk > 0;
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
  }

  StringRef getPassName() const override {
    return "Interprocedural Store Sinking";
  }
};

char IPStoreSinking::ID = 0;

static RegisterPass<IPStoreSinking> X("ip-sink",
                                      "Interprocedural Store Sinking");

llvm::ModulePass *createIPStoreSinkingPass() { return new IPStoreSinking(); }

} // namespace transforms
} // namespace previrt
