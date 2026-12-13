//===-- PRUE.cpp --------------------------------------------------------===//
//
// Optimizer-friendly event quantification based on delayed delta-counter
// updates and a late PRUE rewrite.
//
// ASPLOS 2026: Optimizer-Friendly Instrumentation for Event Quantification with
// PRUE Algorithm
//===----------------------------------------------------------------------===//

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include "Transform/Nisse/Nisse.h"

#include <algorithm>
#include <system_error>
#include <vector>

using namespace llvm;

namespace nisse {

namespace {

constexpr const char *kPrueCounterArrayName = "prue-counter-array";
constexpr const char *kPrueIndexArrayName = "prue-index-array";
constexpr const char *kPrueUpdateMetadata = "nisse.prue.update";

struct UpdateTask {
  StoreInst *store = nullptr;
  GlobalVariable *counter_array = nullptr;
  uint64_t counter_index = 0;
};

struct ParsedUpdate {
  StoreInst *store = nullptr;
  LoadInst *old_load = nullptr;
  BinaryOperator *add = nullptr;
  Instruction *ptr_inst = nullptr;
  SmallVector<Instruction *, 4> synthetic_insts;
  Value *operand = nullptr;
  GlobalVariable *counter_array = nullptr;
  uint64_t counter_index = 0;
};

struct FunctionPRUEContext {
  Function &function;
  DominatorTree dt;
  PostDominatorTree pdt;
  LoopInfo li;
  bool dt_valid = false;
  bool li_valid = false;
  bool pdt_valid = false;

  explicit FunctionPRUEContext(Function &function) : function(function) {}

  DominatorTree &getDT() {
    if (!dt_valid) {
      dt.recalculate(function);
      dt_valid = true;
    }
    return dt;
  }

  LoopInfo &getLI() {
    if (!li_valid) {
      li = LoopInfo(getDT());
      li_valid = true;
    }
    return li;
  }

  PostDominatorTree &getPDT() {
    if (!pdt_valid) {
      pdt.recalculate(function);
      pdt_valid = true;
    }
    return pdt;
  }

  void markPDTDirty() { pdt_valid = false; }
};

struct LoopClosure {
  SmallPtrSet<Value *, 16> members;
  SmallVector<PHINode *, 8> phis;
  SmallVector<SelectInst *, 8> selects;
  SmallVector<Instruction *, 8> wrappers;
  SmallVector<BinaryOperator *, 8> adds;
};

// Inspects return blocks once: detects musttail returns and unifies multiple
// return blocks if no musttail return is present.
static bool prepareReturnsForDelta(Function &F, bool &has_musttail) {
  has_musttail = false;
  SmallVector<BasicBlock *, 8> returning_blocks;

  for (BasicBlock &BB : F) {
    auto *ret = dyn_cast<ReturnInst>(BB.getTerminator());
    if (!ret)
      continue;
    if (const Instruction *prev = ret->getPrevNonDebugInstruction()) {
      if (const auto *call = dyn_cast<CallInst>(prev)) {
        if (call->isMustTailCall()) {
          has_musttail = true;
          return false;
        }
      }
    }
    returning_blocks.push_back(&BB);
  }

  if (returning_blocks.size() <= 1)
    return false;

  BasicBlock *new_ret_block =
      BasicBlock::Create(F.getContext(), "UnifiedReturnBlock", &F);

  PHINode *phi = nullptr;
  if (F.getReturnType()->isVoidTy()) {
    ReturnInst::Create(F.getContext(), nullptr, new_ret_block);
  } else {
    phi = PHINode::Create(F.getReturnType(), returning_blocks.size(),
                          "UnifiedRetVal");
    new_ret_block->getInstList().push_back(phi);
    ReturnInst::Create(F.getContext(), phi, new_ret_block);
  }

  for (BasicBlock *BB : returning_blocks) {
    if (phi) {
      phi->addIncoming(BB->getTerminator()->getOperand(0), BB);
    }
    BB->getInstList().pop_back();
    BranchInst::Create(new_ret_block, BB);
  }

  return true;
}

static size_t countFunctionEdges(const Function &F) {
  size_t total = 0;
  for (const BasicBlock &BB : F) {
    total += BB.getTerminator()->getNumSuccessors();
  }
  return total;
}

static MDNode *makePrueMetadata(LLVMContext &ctx, Type *int64Ty,
                                uint64_t counter_index) {
  Metadata *ops[] = {
      ConstantAsMetadata::get(ConstantInt::get(int64Ty, counter_index))};
  return MDNode::get(ctx, ops);
}

static bool extractCounterIndex(const StoreInst *store, unsigned prueMDKind,
                                uint64_t &counter_index) {
  if (!store->hasMetadataOtherThanDebugLoc())
    return false;
  auto *node = store->getMetadata(prueMDKind);
  if (!node || node->getNumOperands() != 1) {
    return false;
  }
  auto *meta = dyn_cast<ConstantAsMetadata>(node->getOperand(0).get());
  if (!meta) {
    return false;
  }
  auto *constant = dyn_cast<ConstantInt>(meta->getValue());
  if (!constant) {
    return false;
  }
  counter_index = constant->getZExtValue();
  return true;
}

static Value *castToInt64(Value *value, IRBuilder<> &builder) {
  Type *int64Ty = builder.getInt64Ty();
  if (value->getType() == int64Ty) {
    return value;
  }
  if (value->getType()->isIntegerTy()) {
    return builder.CreateIntCast(value, int64Ty, true);
  }
  if (value->getType()->isPointerTy()) {
    return builder.CreatePtrToInt(value, int64Ty);
  }
  return value;
}

static bool isTransparentPrueWrapperOpcode(unsigned opcode) {
  switch (opcode) {
  case Instruction::Trunc:
  case Instruction::ZExt:
  case Instruction::SExt:
  case Instruction::BitCast:
  case Instruction::PtrToInt:
  case Instruction::IntToPtr:
  case Instruction::Freeze:
    return true;
  default:
    return false;
  }
}

static bool isTransparentPrueWrapper(const Value *value) {
  auto *op = dyn_cast<Operator>(value);
  return op && op->getNumOperands() == 1 &&
         isTransparentPrueWrapperOpcode(op->getOpcode());
}

static Value *getTransparentPrueOperand(Value *value) {
  if (!isTransparentPrueWrapper(value)) {
    return nullptr;
  }
  return cast<Operator>(value)->getOperand(0);
}

static Value *stripTransparentPrueWrappers(Value *value) {
  while (Value *wrapped = getTransparentPrueOperand(value)) {
    value = wrapped;
  }
  return value;
}

static Instruction *getPointerInstruction(Value *value) {
  value = value->stripPointerCasts();
  return dyn_cast<Instruction>(value);
}

static BasicBlock *getDefBlock(Function &function, Value *value) {
  value = stripTransparentPrueWrappers(value);
  if (auto *inst = dyn_cast<Instruction>(value)) {
    return inst->getParent();
  }
  if (isa<Argument>(value)) {
    return &function.getEntryBlock();
  }
  return nullptr;
}

static bool extractCounterLocation(StoreInst *store,
                                   GlobalVariable *&counter_array,
                                   uint64_t &counter_index) {
  auto *gep = dyn_cast<GEPOperator>(store->getPointerOperand());
  if (!gep || gep->getNumOperands() < 2) {
    return false;
  }

  counter_array =
      dyn_cast<GlobalVariable>(gep->getPointerOperand()->stripPointerCasts());
  if (!counter_array) {
    return false;
  }

  auto *index =
      dyn_cast<ConstantInt>(gep->getOperand(gep->getNumOperands() - 1));
  if (!index) {
    return false;
  }
  counter_index = index->getZExtValue();
  return true;
}

// Memoized O(|Add DAG|) count of matching old_load occurrences, avoiding
// exponential traversal and O(N^2) vector copying on shared Add DAGs.
static uint8_t countMatchingOldLoads(Value *current, Value *store_ptr,
                                     LoadInst *&old_load,
                                     SmallDenseMap<Value *, uint8_t, 16> &memo) {
  auto it = memo.find(current);
  if (it != memo.end()) {
    return it->second;
  }

  uint8_t count = 0;
  if (auto *candidate = dyn_cast<LoadInst>(current)) {
    if (candidate->getPointerOperand()->stripPointerCasts() == store_ptr) {
      if (old_load && old_load != candidate) {
        count = 2;
      } else {
        old_load = candidate;
        count = 1;
      }
    }
  } else if (auto *current_add = dyn_cast<BinaryOperator>(current)) {
    if (current_add->getOpcode() == Instruction::Add) {
      const uint8_t lhs =
          countMatchingOldLoads(current_add->getOperand(0), store_ptr, old_load,
                                memo);
      if (lhs >= 2) {
        count = 2;
      } else {
        const uint8_t rhs =
            countMatchingOldLoads(current_add->getOperand(1), store_ptr,
                                  old_load, memo);
        count = static_cast<uint8_t>(std::min<unsigned>(2u, lhs + rhs));
      }
    }
  }

  memo[current] = count;
  return count;
}

static bool parseUpdateStore(StoreInst *store, GlobalVariable *counter_array,
                             uint64_t counter_index, ParsedUpdate &parsed) {
  auto *root = store->getValueOperand();
  auto *root_add = dyn_cast<BinaryOperator>(root);
  if (!root_add || root_add->getOpcode() != Instruction::Add) {
    return false;
  }

  Value *store_ptr = store->getPointerOperand()->stripPointerCasts();
  LoadInst *old_load = nullptr;
  SmallDenseMap<Value *, uint8_t, 16> memo;
  if (countMatchingOldLoads(root, store_ptr, old_load, memo) != 1 ||
      !old_load) {
    return false;
  }

  // Follow the unique path from root down to old_load to collect delta terms
  // in linear time without copying vectors.
  SmallVector<Value *, 8> delta_terms;
  Value *cur = root;
  while (cur != old_load) {
    auto *cur_add = cast<BinaryOperator>(cur);
    Value *lhs = cur_add->getOperand(0);
    Value *rhs = cur_add->getOperand(1);
    if (memo.lookup(lhs) == 1) {
      delta_terms.push_back(rhs);
      cur = lhs;
    } else {
      delta_terms.push_back(lhs);
      cur = rhs;
    }
  }
  std::reverse(delta_terms.begin(), delta_terms.end());

  parsed.synthetic_insts.clear();
  Value *operand = nullptr;
  if (delta_terms.empty()) {
    operand = ConstantInt::get(Type::getInt64Ty(store->getContext()), 0);
  } else if (delta_terms.size() == 1) {
    operand = delta_terms.front();
  } else {
    IRBuilder<> builder(store);
    Value *acc = castToInt64(delta_terms.front(), builder);
    if (acc != delta_terms.front()) {
      if (auto *cast_inst = dyn_cast<Instruction>(acc))
        parsed.synthetic_insts.push_back(cast_inst);
    }
    for (unsigned i = 1; i < delta_terms.size(); ++i) {
      Value *rhs = castToInt64(delta_terms[i], builder);
      if (rhs != delta_terms[i]) {
        if (auto *cast_inst = dyn_cast<Instruction>(rhs))
          parsed.synthetic_insts.push_back(cast_inst);
      }
      acc = builder.CreateAdd(acc, rhs,
                              i + 1 == delta_terms.size() ? "prue.delta.expr"
                                                          : "prue.delta.part");
      if (auto *add_inst = dyn_cast<Instruction>(acc))
        parsed.synthetic_insts.push_back(add_inst);
    }
    operand = acc;
  }

  parsed.store = store;
  parsed.old_load = old_load;
  parsed.add = root_add;
  parsed.ptr_inst = getPointerInstruction(store_ptr);
  parsed.operand = operand;
  parsed.counter_array = counter_array;
  parsed.counter_index = counter_index;
  return true;
}

static void eraseIfDead(Instruction *inst) {
  if (inst && inst->use_empty()) {
    inst->eraseFromParent();
  }
}

static void cleanupSynthetic(const ParsedUpdate &update) {
  for (auto it = update.synthetic_insts.rbegin(),
            end = update.synthetic_insts.rend();
       it != end; ++it) {
    eraseIfDead(*it);
  }
}

static void eraseUpdate(const ParsedUpdate &update) {
  StoreInst *store = update.store;
  BinaryOperator *add = update.add;
  LoadInst *old_load = update.old_load;
  Instruction *ptr_inst = update.ptr_inst;

  store->eraseFromParent();
  cleanupSynthetic(update);
  eraseIfDead(add);
  eraseIfDead(old_load);
  eraseIfDead(ptr_inst);
}

static StoreInst *createUpdate(BasicBlock *block, GlobalVariable *counter_array,
                               uint64_t counter_index, Value *operand,
                               bool add_metadata, unsigned prueMDKind = 0) {
  IRBuilder<> builder(block->getTerminator());
  Type *int64Ty = builder.getInt64Ty();
  Value *index_list[] = {builder.getInt32(0), builder.getInt32(counter_index)};
  auto *ptr = builder.CreateInBoundsGEP(counter_array->getValueType(),
                                        counter_array, index_list);
  auto *old_value = builder.CreateLoad(int64Ty, ptr);
  auto *delta_value = castToInt64(operand, builder);
  auto *new_value = builder.CreateAdd(old_value, delta_value, "prue.update");
  auto *store = builder.CreateStore(new_value, ptr);
  if (add_metadata) {
    store->setMetadata(
        prueMDKind,
        makePrueMetadata(builder.getContext(), int64Ty, counter_index));
  }
  return store;
}

static bool isZeroValue(Value *value) {
  value = stripTransparentPrueWrappers(value);
  auto *constant = dyn_cast<ConstantInt>(value);
  return constant && constant->isZero();
}

static BasicBlock *findRelocationTarget(const ParsedUpdate &update,
                                        FunctionPRUEContext &ctx) {
  BasicBlock *use_block = update.store->getParent();
  BasicBlock *def_block = getDefBlock(ctx.function, update.operand);
  if (!def_block || def_block == use_block) {
    return nullptr;
  }

  DominatorTree &dt = ctx.getDT();
  DomTreeNode *node = dt.getNode(use_block);
  DomTreeNode *def_node = dt.getNode(def_block);
  if (!node || !def_node)
    return nullptr;

  LoopInfo &li = ctx.getLI();
  Loop *use_loop = li.getLoopFor(use_block);
  PostDominatorTree &pdt = ctx.getPDT();
  DomTreeNode *use_pdt_node = pdt.getNode(use_block);

  BasicBlock *candidate = nullptr;
  while (node && node->getIDom()) {
    node = node->getIDom();
    BasicBlock *current = node->getBlock();
    if (li.getLoopFor(current) != use_loop) {
      break;
    }
    if (!dt.dominates(def_node, node)) {
      break;
    }
    if (!pdt.dominates(use_pdt_node, pdt.getNode(current))) {
      continue;
    }
    candidate = current;
  }

  return candidate;
}

static bool applySplit(const ParsedUpdate &update,
                       SmallVectorImpl<UpdateTask> &worklist,
                       FunctionPRUEContext &ctx) {
  auto *phi = dyn_cast<PHINode>(update.operand);
  if (!phi || phi->getParent() != update.store->getParent()) {
    return false;
  }

  const unsigned num_incoming = phi->getNumIncomingValues();
  for (unsigned i = 0; i < num_incoming; ++i) {
    if (phi->getIncomingValue(i) == phi) {
      return false;
    }
  }

  SmallVector<BasicBlock *, 4> incoming_blocks;
  SmallVector<Value *, 4> incoming_values;
  incoming_blocks.reserve(num_incoming);
  incoming_values.reserve(num_incoming);
  for (unsigned i = 0; i < num_incoming; ++i) {
    Value *incoming_val = phi->getIncomingValue(i);
    // Zero arms would be immediately eliminated on the next worklist iteration;
    // skip splitting and instruction churn for them.
    if (isZeroValue(incoming_val))
      continue;
    incoming_blocks.push_back(phi->getIncomingBlock(i));
    incoming_values.push_back(incoming_val);
  }

  BasicBlock *phi_block = phi->getParent();
  eraseUpdate(update);

  bool split_created_block = false;
  for (unsigned i = 0; i < incoming_blocks.size(); ++i) {
    BasicBlock *pred = incoming_blocks[i];
    BasicBlock *target_block = nullptr;
    if (pred != phi_block && pred->getSingleSuccessor() == phi_block) {
      // Unconditional non-self edge: place update directly in pred without
      // mutating the CFG or creating empty trampoline blocks.
      target_block = pred;
    } else {
      DominatorTree &dt = ctx.getDT();
      LoopInfo &li = ctx.getLI();
      target_block = SplitEdge(pred, phi_block, &dt, &li);
      if (target_block != pred && target_block != phi_block)
        split_created_block = true;
    }

    StoreInst *store =
        createUpdate(target_block, update.counter_array, update.counter_index,
                     incoming_values[i], false);
    worklist.push_back(
        UpdateTask{store, update.counter_array, update.counter_index});
  }

  if (split_created_block)
    ctx.markPDTDirty();
  return true;
}

static SmallVector<Loop *, 4> getExitLoops(BasicBlock *block, LoopInfo &li) {
  SmallVector<Loop *, 4> loops;
  SmallPtrSet<Loop *, 8> seen;
  for (BasicBlock *pred : predecessors(block)) {
    for (Loop *loop = li.getLoopFor(pred); loop; loop = loop->getParentLoop()) {
      if (loop->contains(block) || !seen.insert(loop).second) {
        continue;
      }
      loops.push_back(loop);
    }
  }
  std::stable_sort(loops.begin(), loops.end(), [](Loop *lhs, Loop *rhs) {
    return lhs->getLoopDepth() < rhs->getLoopDepth();
  });
  return loops;
}

static void enqueueLoopClosureValue(Value *value, LoopClosure &closure,
                                    SmallVectorImpl<Value *> &worklist) {
  if (!closure.members.insert(value).second) {
    return;
  }

  if (auto *inst = dyn_cast<Instruction>(value)) {
    switch (inst->getOpcode()) {
    case Instruction::PHI:
      closure.phis.push_back(cast<PHINode>(inst));
      break;
    case Instruction::Select:
      closure.selects.push_back(cast<SelectInst>(inst));
      break;
    case Instruction::Add:
      closure.adds.push_back(cast<BinaryOperator>(inst));
      break;
    default:
      if (isTransparentPrueWrapperOpcode(inst->getOpcode()) &&
          inst->getNumOperands() == 1) {
        closure.wrappers.push_back(inst);
      }
      break;
    }
  }

  worklist.push_back(value);
}

static bool isClosureValueOrZero(Value *value, const LoopClosure &closure) {
  return closure.members.count(value) || isZeroValue(value);
}

static bool isIgnorableClosureUser(const User *user) {
  auto *inst = dyn_cast<Instruction>(user);
  return isa_and_nonnull<DbgInfoIntrinsic>(inst);
}

static bool hasOnlyPrueClosureUsers(const ParsedUpdate &update,
                                    const LoopClosure &closure) {
  for (Value *member : closure.members) {
    for (User *user : member->users()) {
      if (user == update.add || closure.members.count(user) ||
          isIgnorableClosureUser(user)) {
        continue;
      }
      return false;
    }
  }

  return true;
}

static bool collectLoopClosure(const ParsedUpdate &update,
                               FunctionPRUEContext &ctx, LoopClosure &closure) {
  // Constants have module-wide user lists across all functions and can never
  // form a function-local loop closure.
  if (!isa<Instruction>(update.operand) && !isa<Argument>(update.operand)) {
    return false;
  }

  BasicBlock *store_block = update.store->getParent();
  PostDominatorTree &pdt = ctx.getPDT();
  DomTreeNode *store_pdt_node = pdt.getNode(store_block);

  auto storePostDominates = [&](BasicBlock *bb) -> bool {
    if (bb == store_block)
      return true;
    return pdt.dominates(store_pdt_node, pdt.getNode(bb));
  };

  SmallVector<Value *, 16> worklist;
  enqueueLoopClosureValue(update.operand, closure, worklist);

  size_t head = 0;
  while (head < worklist.size()) {
    Value *current = worklist[head++];

    for (User *user : current->users()) {
      if (user == update.add) {
        continue;
      }

      auto *inst = dyn_cast<Instruction>(user);
      if (!inst) {
        continue;
      }

      const unsigned opcode = inst->getOpcode();
      if (opcode == Instruction::PHI) {
        if (!storePostDominates(inst->getParent()))
          return false;
        enqueueLoopClosureValue(inst, closure, worklist);
      } else if (opcode == Instruction::Select) {
        auto *select = cast<SelectInst>(inst);
        if (select->getTrueValue() != current &&
            select->getFalseValue() != current) {
          continue;
        }
        if (!storePostDominates(inst->getParent()))
          return false;
        enqueueLoopClosureValue(select, closure, worklist);
      } else if (opcode == Instruction::Add) {
        if (!storePostDominates(inst->getParent()))
          return false;
        enqueueLoopClosureValue(inst, closure, worklist);
      } else if (inst->getNumOperands() == 1 &&
                 isTransparentPrueWrapperOpcode(opcode)) {
        if (inst->getOperand(0) != current) {
          continue;
        }
        if (!storePostDominates(inst->getParent()))
          return false;
        enqueueLoopClosureValue(inst, closure, worklist);
      }
    }
  }

  for (PHINode *phi : closure.phis) {
    for (unsigned i = 0, e = phi->getNumIncomingValues(); i < e; ++i) {
      Value *incoming = phi->getIncomingValue(i);
      if (!isClosureValueOrZero(incoming, closure)) {
        return false;
      }
    }
  }

  for (SelectInst *select : closure.selects) {
    if (!isClosureValueOrZero(select->getTrueValue(), closure) ||
        !isClosureValueOrZero(select->getFalseValue(), closure)) {
      return false;
    }
  }

  for (BinaryOperator *add : closure.adds) {
    const bool lhs_in = closure.members.count(add->getOperand(0));
    const bool rhs_in = closure.members.count(add->getOperand(1));
    if (lhs_in == rhs_in) {
      return false;
    }
  }

  return true;
}

static bool
getSingleExitingBlock(Loop *loop, BasicBlock *&exiting_block,
                      SmallVectorImpl<BasicBlock *> &outside_succs) {
  exiting_block = nullptr;
  outside_succs.clear();
  SmallPtrSet<BasicBlock *, 4> seen_succs;

  for (BasicBlock *BB : loop->blocks()) {
    for (BasicBlock *succ : successors(BB)) {
      if (loop->contains(succ)) {
        continue;
      }
      if (exiting_block && exiting_block != BB) {
        return false;
      }
      exiting_block = BB;
      if (seen_succs.insert(succ).second) {
        outside_succs.push_back(succ);
      }
    }
  }

  return exiting_block && !outside_succs.empty();
}

static bool isDefinedOutsideLoop(Value *value, Loop *loop, Function &function) {
  if (isZeroValue(value)) {
    return false;
  }

  BasicBlock *def_block = getDefBlock(function, value);
  return !def_block || !loop->contains(def_block);
}

static Value *getExternalOperand(BinaryOperator *add,
                                 const LoopClosure &closure) {
  if (closure.members.count(add->getOperand(0))) {
    return add->getOperand(1);
  }
  return add->getOperand(0);
}

// Combined loop offload / unpack rewrite that computes exit loops and
// LoopClosure only once instead of duplicating both on offload fallback.
static bool applyLoopRewrite(const ParsedUpdate &update,
                             SmallVectorImpl<UpdateTask> &worklist,
                             FunctionPRUEContext &ctx) {
  if (!isa<Instruction>(update.operand) && !isa<Argument>(update.operand)) {
    return false;
  }

  SmallVector<Loop *, 4> loops =
      getExitLoops(update.store->getParent(), ctx.getLI());
  if (loops.empty()) {
    return false;
  }

  LoopClosure closure;
  if (!collectLoopClosure(update, ctx, closure) || closure.adds.empty()) {
    return false;
  }

  // First try offload when closure has a single add and no external users.
  if (closure.adds.size() == 1 && hasOnlyPrueClosureUsers(update, closure)) {
    BinaryOperator *x_plus = closure.adds.front();
    BasicBlock *def_block = x_plus->getParent();
    PostDominatorTree &pdt = ctx.getPDT();
    DomTreeNode *def_pdt_node = pdt.getNode(def_block);

    Loop *selected_loop = nullptr;
    BasicBlock *selected_exiting_block = nullptr;
    SmallVector<BasicBlock *, 4> selected_outside_succs;

    for (Loop *loop : loops) {
      if (!loop->contains(def_block)) {
        continue;
      }
      if (!pdt.dominates(def_pdt_node, pdt.getNode(loop->getHeader()))) {
        continue;
      }

      BasicBlock *exiting_block = nullptr;
      SmallVector<BasicBlock *, 4> outside_succs;
      if (!getSingleExitingBlock(loop, exiting_block, outside_succs)) {
        continue;
      }

      selected_loop = loop;
      selected_exiting_block = exiting_block;
      selected_outside_succs = std::move(outside_succs);
      break;
    }

    if (selected_loop) {
      for (PHINode *phi : closure.phis) {
        Constant *zero = ConstantInt::get(phi->getType(), 0);
        for (unsigned i = 0, e = phi->getNumIncomingValues(); i < e; ++i) {
          if (isDefinedOutsideLoop(phi->getIncomingValue(i), selected_loop,
                                   ctx.function)) {
            phi->setIncomingValue(i, zero);
          }
        }
      }

      for (SelectInst *select : closure.selects) {
        Constant *zero = ConstantInt::get(select->getType(), 0);
        if (isDefinedOutsideLoop(select->getTrueValue(), selected_loop,
                                 ctx.function)) {
          select->setTrueValue(zero);
        }
        if (isDefinedOutsideLoop(select->getFalseValue(), selected_loop,
                                 ctx.function)) {
          select->setFalseValue(zero);
        }
      }

      DominatorTree &dt = ctx.getDT();
      LoopInfo &li = ctx.getLI();
      bool split_created_block = false;
      SmallVector<UpdateTask, 4> new_tasks;
      for (BasicBlock *outside_succ : selected_outside_succs) {
        BasicBlock *dedicated_exit =
            SplitEdge(selected_exiting_block, outside_succ, &dt, &li);
        if (dedicated_exit != selected_exiting_block &&
            dedicated_exit != outside_succ) {
          split_created_block = true;
        }
        StoreInst *store =
            createUpdate(dedicated_exit, update.counter_array,
                         update.counter_index, x_plus, false);
        new_tasks.push_back(
            UpdateTask{store, update.counter_array, update.counter_index});
      }

      eraseUpdate(update);
      for (const UpdateTask &subtask : new_tasks) {
        worklist.push_back(subtask);
      }
      if (split_created_block)
        ctx.markPDTDirty();
      return true;
    }
  }

  // Fallback: unpack each add in the loop closure.
  SmallVector<UpdateTask, 4> new_tasks;
  new_tasks.reserve(closure.adds.size());
  for (BinaryOperator *add : closure.adds) {
    StoreInst *store = createUpdate(add->getParent(), update.counter_array,
                                    update.counter_index,
                                    getExternalOperand(add, closure), false);
    new_tasks.push_back(
        UpdateTask{store, update.counter_array, update.counter_index});
  }

  eraseUpdate(update);
  for (const UpdateTask &subtask : new_tasks) {
    worklist.push_back(subtask);
  }
  return true;
}

} // namespace

PreservedAnalyses DeltaCounterPass::run(Module &M, ModuleAnalysisManager &MAM) {
  (void)MAM;
  LLVMContext &ctx = M.getContext();
  const unsigned prueMDKind = ctx.getMDKindID(kPrueUpdateMetadata);
  Type *int64Ty = Type::getInt64Ty(ctx);
  Type *int32Ty = Type::getInt32Ty(ctx);
  Value *zero64 = ConstantInt::get(int64Ty, 0);
  Value *zero32 = ConstantInt::get(int32Ty, 0);
  Value *one64 = ConstantInt::get(int64Ty, 1);

  NumEdges = 0;
  Offset = 0;

  SmallVector<std::pair<Function *, int>, 32> funcs_to_instrument;
  {
    std::error_code EC;
    raw_fd_ostream outfile("info.prof", EC, sys::fs::OF_Text);

    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      bool has_musttail = false;
      prepareReturnsForDelta(F, has_musttail);
      if (has_musttail) {
        // Preserve the paper's single-root PRUE model by skipping functions
        // whose musttail returns cannot be merged into a unified exit block.
        continue;
      }
      SplitAllCriticalEdges(F);

      int size = static_cast<int>(countFunctionEdges(F));
      if (size == 0)
        continue;

      NumEdges += size;
      funcs_to_instrument.emplace_back(&F, size);
      if (!EC)
        outfile << F.getName() << ' ' << size << '\n';
    }
  }

  ArrayType *counterArrayType = ArrayType::get(int64Ty, NumEdges);
  CounterArray = new GlobalVariable(
      M, counterArrayType, false, GlobalValue::ExternalLinkage,
      Constant::getNullValue(counterArrayType), kPrueCounterArrayName);

  ArrayType *indexArrayType = ArrayType::get(int32Ty, NumEdges);
  IndexArray = new GlobalVariable(
      M, indexArrayType, false, GlobalValue::ExternalLinkage,
      Constant::getNullValue(indexArrayType), kPrueIndexArrayName);

  SmallVector<AllocaInst *, 32> local_counters;
  for (const auto &entry : funcs_to_instrument) {
    Function &F = *entry.first;
    const int size = entry.second;

    IRBuilder<> entry_builder(&F.getEntryBlock(), F.getEntryBlock().begin());
    local_counters.clear();
    local_counters.reserve(size);

    for (int local_idx = 0; local_idx < size; ++local_idx) {
      const int global_idx = Offset + local_idx;
      AllocaInst *slot = entry_builder.CreateAlloca(
          int64Ty, nullptr, "prue.delta." + Twine(global_idx));
      entry_builder.CreateStore(zero64, slot);
      local_counters.push_back(slot);

      auto *counter_index = ConstantInt::get(int32Ty, local_idx);
      Value *index_list[] = {zero32, ConstantInt::get(int32Ty, global_idx)};
      auto *global_index = entry_builder.CreateInBoundsGEP(
          indexArrayType, IndexArray, index_list);
      entry_builder.CreateStore(counter_index, global_index);
    }

    // Instrument each CFG edge directly without constructing temporary Edge
    // objects or repeating O(K) getUniqueSuccessor() per switch target.
    BasicBlock *entry_bb = &F.getEntryBlock();
    unsigned local_index = 0;
    for (BasicBlock &BB : F) {
      BasicBlock *unique_succ = BB.getSingleSuccessor();
      if (!unique_succ && BB.getTerminator()->getNumSuccessors() > 1)
        unique_succ = BB.getUniqueSuccessor();
      Instruction *bb_term = BB.getTerminator();

      for (BasicBlock *succ : successors(&BB)) {
        Instruction *insert_pt = (unique_succ == succ)
                                     ? bb_term
                                     : &*succ->getFirstInsertionPt();
        if (insert_pt->getParent() == entry_bb)
          insert_pt = entry_bb->getTerminator();

        IRBuilder<> edge_builder(insert_pt);
        AllocaInst *slot = local_counters[local_index++];
        auto *current = edge_builder.CreateLoad(int64Ty, slot);
        auto *updated = edge_builder.CreateAdd(current, one64);
        edge_builder.CreateStore(updated, slot);
      }

      if (auto *ret = dyn_cast<ReturnInst>(bb_term)) {
        IRBuilder<> ret_builder(ret);
        for (unsigned i = 0; i < local_counters.size(); ++i) {
          uint64_t global_index = static_cast<uint64_t>(Offset + i);
          Value *counter_index[] = {zero32,
                                    ConstantInt::get(int32Ty, global_index)};
          auto *global_ptr = ret_builder.CreateInBoundsGEP(
              counterArrayType, CounterArray, counter_index);
          auto *old_value = ret_builder.CreateLoad(int64Ty, global_ptr);
          auto *delta_value = ret_builder.CreateLoad(int64Ty, local_counters[i]);
          auto *new_value = ret_builder.CreateAdd(old_value, delta_value,
                                                  "prue.delayed.update");
          auto *store = ret_builder.CreateStore(new_value, global_ptr);
          store->setMetadata(prueMDKind,
                             makePrueMetadata(ctx, int64Ty, global_index));
        }
      }
    }

    if (F.getName() == "main") {
      insertExitFn(M, F, CounterArray, IndexArray, NumEdges);
    }

    Offset += size;
  }

  return PreservedAnalyses::none();
}

PreservedAnalyses PruePass::run(Module &M, ModuleAnalysisManager &) {
  bool changed = false;
  const unsigned prueMDKind = M.getContext().getMDKindID(kPrueUpdateMetadata);

  SmallVector<UpdateTask, 32> roots;
  SmallVector<UpdateTask, 16> worklist;

  for (Function &F : M) {
    if (F.isDeclaration()) {
      continue;
    }

    roots.clear();
    for (Instruction &inst : instructions(F)) {
      auto *store = dyn_cast<StoreInst>(&inst);
      if (!store) {
        continue;
      }

      uint64_t counter_index = 0;
      if (!extractCounterIndex(store, prueMDKind, counter_index)) {
        continue;
      }

      GlobalVariable *counter_array = nullptr;
      uint64_t ptr_index = 0;
      if (!extractCounterLocation(store, counter_array, ptr_index)) {
        continue;
      }
      if (ptr_index != counter_index) {
        continue;
      }

      roots.push_back(UpdateTask{store, counter_array, counter_index});
    }

    if (roots.empty()) {
      continue;
    }

    FunctionPRUEContext ctx(F);
    for (const UpdateTask &root : roots) {
      worklist.clear();
      worklist.push_back(root);

      size_t head = 0;
      while (head < worklist.size()) {
        UpdateTask task = worklist[head++];
        if (!task.store || !task.store->getParent()) {
          continue;
        }

        ParsedUpdate update;
        if (!parseUpdateStore(task.store, task.counter_array,
                              task.counter_index, update)) {
          continue;
        }

        if (isZeroValue(update.operand)) {
          eraseUpdate(update);
          changed = true;
          continue;
        }

        if (BasicBlock *relocate_target = findRelocationTarget(update, ctx)) {
          StoreInst *store =
              createUpdate(relocate_target, update.counter_array,
                           update.counter_index, update.operand, false);
          eraseUpdate(update);
          worklist.push_back(
              UpdateTask{store, update.counter_array, update.counter_index});
          changed = true;
          continue;
        }

        if (applySplit(update, worklist, ctx)) {
          changed = true;
          continue;
        }

        if (applyLoopRewrite(update, worklist, ctx)) {
          changed = true;
          continue;
        }

        // No rewrite fired; drop any unused synthetic delta instructions.
        cleanupSynthetic(update);
      }
    }
  }

  return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace nisse
