#include "IR/UseTraceSSA/LLVMImporter.h"

#include "IR/UseTraceSSA/InstructionLabels.h"

#include <memory>
#include <stdexcept>
#include <utility>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/ModuleSlotTracker.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>

namespace lotus {
namespace usetracessa {
namespace {

std::string valueName(const llvm::Value &value, llvm::ModuleSlotTracker &slots) {
  std::string result;
  llvm::raw_string_ostream out(result);
  value.printAsOperand(out, false, slots);
  out.flush();
  return result;
}

std::string instructionText(const llvm::Instruction &instruction, llvm::ModuleSlotTracker &slots) {
  std::string result;
  llvm::raw_string_ostream out(result);
  instruction.print(out, slots);
  out.flush();
  return result;
}

bool track(const llvm::Value &value, const LLVMHistoryOptions &options) {
  const llvm::Type *type = value.getType();
  if (type->isVoidTy() || type->isLabelTy() || type->isMetadataTy() ||
      type->isTokenTy())
    return false;
  if (options.pointersOnly && !type->isPointerTy()) return false;
  return llvm::isa<llvm::Argument>(value) || llvm::isa<llvm::Instruction>(value) ||
         (options.trackGlobalAddresses && llvm::isa<llvm::GlobalVariable>(value));
}

} // namespace

ValueID LLVMHistoryResult::valueID(const llvm::Value &value) const {
  auto found = ValueIDs.find(&value);
  return found == ValueIDs.end() ? InvalidID : found->second;
}

VersionID LLVMHistoryResult::definition(const llvm::Value &value) const {
  ValueID id = valueID(value);
  return id == InvalidID ? InvalidID : History.definition(id);
}

BlockID LLVMHistoryResult::blockID(const llvm::BasicBlock &block) const {
  auto found = BlockIDs.find(&block);
  return found == BlockIDs.end() ? InvalidID : found->second;
}

SiteID LLVMHistoryResult::siteID(const llvm::Instruction &instruction) const {
  auto found = InstructionSites.find(&instruction);
  return found == InstructionSites.end() ? InvalidID : found->second;
}

std::vector<LLVMOperandVersion>
LLVMHistoryResult::uses(const llvm::Use &operand) const {
  std::vector<LLVMOperandVersion> result;
  auto found = Bindings.find(&operand);
  if (found == Bindings.end()) return result;
  result.reserve(found->second.size());
  for (const Binding &binding : found->second)
    if (const UseVersion *use = History.use(binding.site, binding.value))
      result.push_back({binding.edge, *use});
  return result;
}

LLVMHistoryResult LLVMHistoryBuilder::build(const llvm::Function &function,
                                   LLVMHistoryOptions options) {
  return buildImpl(function, options, nullptr);
}

std::vector<LLVMHistoryResult>
LLVMHistoryBuilder::build(const llvm::Module &module,
                          LLVMHistoryOptions options) {
  std::string diagnostic;
  llvm::raw_string_ostream diagnostics(diagnostic);
  if (llvm::verifyModule(module, &diagnostics)) {
    diagnostics.flush();
    throw std::invalid_argument("UseTraceSSA: invalid LLVM module: " +
                                diagnostic);
  }
  detail::InstructionLabels labels(
      module,
      [](const llvm::Instruction &instruction) {
        return !llvm::isa<llvm::PHINode>(instruction) &&
               !llvm::isa<llvm::DbgInfoIntrinsic>(instruction);
      },
      true, false);
  std::vector<LLVMHistoryResult> results;
  llvm::ModuleSlotTracker slots(&module, false);
  for (const auto &function : module)
    if (!function.isDeclaration())
      results.push_back(buildImpl(function, options, &labels, true, &slots));
  return results;
}

LLVMHistoryResult LLVMHistoryBuilder::buildImpl(
    const llvm::Function &function, LLVMHistoryOptions options,
    const detail::InstructionLabels *sharedLabels, bool verified,
    llvm::ModuleSlotTracker *sharedSlots) {
  LLVMHistoryResult result;
  result.Function = &function;
  Program program;
  if (function.isDeclaration()) {
    result.History = Graph::build(std::move(program));
    return result;
  }
  std::string diagnostic;
  llvm::raw_string_ostream diagnostics(diagnostic);
  if (!verified && llvm::verifyFunction(function, &diagnostics)) {
    diagnostics.flush();
    throw std::invalid_argument("UseTraceSSA: invalid LLVM function: " + diagnostic);
  }

  // Operand names need local slots, not a rescan of all function metadata.
  llvm::ModuleSlotTracker localSlots(function.getParent(), false);
  auto &slots = sharedSlots ? *sharedSlots : localSlots;
  slots.incorporateFunction(function);
  std::unique_ptr<detail::InstructionLabels> labels;
  if (!sharedLabels && function.getParent())
    labels = std::make_unique<detail::InstructionLabels>(
        *function.getParent(),
        [&](const llvm::Instruction &instruction) {
          return instruction.getFunction() == &function &&
                 !llvm::isa<llvm::PHINode>(instruction) &&
                 !llvm::isa<llvm::DbgInfoIntrinsic>(instruction);
        },
        true, false);
  if (!sharedLabels)
    sharedLabels = labels.get();

  result.BlockIDs.reserve(function.size());
  for (const llvm::BasicBlock &block : function)
    result.BlockIDs.try_emplace(&block, program.addBlock(valueName(block, slots)));

  auto addValue = [&](const llvm::Value &value) {
    if (!track(value, options) || result.ValueIDs.count(&value)) return;
    ValueID id = program.addValue(valueName(value, slots));
    result.ValueIDs.try_emplace(&value, id);
    result.Values.push_back(&value);
  };
  for (const llvm::Argument &arg : function.args()) addValue(arg);
  for (const llvm::BasicBlock &block : function)
    for (const llvm::Instruction &instruction : block) {
      addValue(instruction);
      if (options.trackGlobalAddresses)
        for (const llvm::Use &operand : instruction.operands())
          if (llvm::isa<llvm::GlobalVariable>(operand.get())) addValue(*operand.get());
    }

  // Preserve LLVM successor indices, including parallel switch edges, in O(deg).
  llvm::DenseMap<const llvm::BasicBlock *, EdgeID> firstEdgeID;
  firstEdgeID.reserve(function.size());
  for (const llvm::BasicBlock &block : function) {
    const llvm::Instruction &term = *block.getTerminator();
    const BlockID fromID = result.BlockIDs.lookup(&block);
    const unsigned numSucc = term.getNumSuccessors();
    if (numSucc == 0)
      continue;
    firstEdgeID.try_emplace(&block, static_cast<EdgeID>(result.Edges.size()));
    if (const auto *branch = llvm::dyn_cast<llvm::BranchInst>(&term)) {
      if (branch->isConditional()) {
        std::string condName = valueName(*branch->getCondition(), slots);
        for (unsigned i = 0; i < 2; ++i) {
          const llvm::BasicBlock *dest = branch->getSuccessor(i);
          program.addEdge(fromID, result.BlockIDs.lookup(dest),
                          (i == 0 ? "true: " : "false: ") + condName);
          result.Edges.push_back({&block, dest, i});
        }
      } else {
        const llvm::BasicBlock *dest = branch->getSuccessor(0);
        program.addEdge(fromID, result.BlockIDs.lookup(dest), "unconditional");
        result.Edges.push_back({&block, dest, 0});
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(&term)) {
      std::string condName = valueName(*sw->getCondition(), slots);
      const llvm::BasicBlock *defDest = sw->getDefaultDest();
      program.addEdge(fromID, result.BlockIDs.lookup(defDest),
                      "default: " + condName);
      result.Edges.push_back({&block, defDest, 0});
      unsigned idx = 1;
      for (const auto &c : sw->cases()) {
        const llvm::BasicBlock *dest = c.getCaseSuccessor();
        program.addEdge(fromID, result.BlockIDs.lookup(dest),
                        "case " + valueName(*c.getCaseValue(), slots) + ": " +
                            condName);
        result.Edges.push_back({&block, dest, idx++});
      }
    } else if (llvm::isa<llvm::InvokeInst>(&term)) {
      for (unsigned i = 0; i < numSucc; ++i) {
        const llvm::BasicBlock *dest = term.getSuccessor(i);
        program.addEdge(fromID, result.BlockIDs.lookup(dest),
                        i == 0 ? "normal" : "unwind");
        result.Edges.push_back({&block, dest, i});
      }
    } else {
      const char *opName = term.getOpcodeName();
      for (unsigned i = 0; i < numSucc; ++i) {
        const llvm::BasicBlock *dest = term.getSuccessor(i);
        program.addEdge(fromID, result.BlockIDs.lookup(dest),
                        std::string(opName) + " successor " + std::to_string(i));
        result.Edges.push_back({&block, dest, i});
      }
    }
  }

  std::vector<ValueID> entryDefinitions;
  for (ValueID v = 0; v < result.Values.size(); ++v)
    if (!llvm::isa<llvm::Instruction>(result.Values[v]))
      entryDefinitions.push_back(v);
  program.addOperation(result.BlockIDs.lookup(&function.getEntryBlock()),
                       "live on entry", {}, std::move(entryDefinitions));

  // Register exact operand identities while grouping repeated values at one
  // site. The core creates one psi for each distinct value at that site.
  llvm::SmallVector<std::pair<const llvm::Use *, ValueID>, 8> tracked;
  auto addSite = [&](BlockID block, EdgeID edge, const std::string &label,
                     llvm::ArrayRef<const llvm::Use *> operands,
                     std::vector<ValueID> definitions) {
    std::vector<ValueID> uses;
    uses.reserve(operands.size());
    tracked.clear();
    for (const llvm::Use *operand : operands) {
      auto found = result.ValueIDs.find(operand->get());
      if (found == result.ValueIDs.end()) continue;
      uses.push_back(found->second);
      tracked.emplace_back(operand, found->second);
    }
    SiteID site = edge == InvalidID
                      ? program.addOperation(block, label, std::move(uses),
                                             std::move(definitions))
                      : program.addEdgeOperation(edge, label, std::move(uses),
                                                 std::move(definitions));
    for (const auto &item : tracked)
      result.Bindings[item.first].push_back({site, item.second, edge});
    return site;
  };

  llvm::SmallVector<const llvm::Use *, 8> operands;
  for (const llvm::BasicBlock &block : function) {
    BlockID blockID = result.BlockIDs.lookup(&block);
    std::vector<ValueID> phiDefinitions;
    for (const llvm::Instruction &instruction : block) {
      if (!llvm::isa<llvm::PHINode>(instruction)) break;
      auto found = result.ValueIDs.find(&instruction);
      if (found != result.ValueIDs.end()) phiDefinitions.push_back(found->second);
    }
    if (!phiDefinitions.empty())
      program.addOperation(blockID, "original phi results", {},
                           std::move(phiDefinitions));
    for (const llvm::Instruction &instruction : block) {
      if (llvm::isa<llvm::PHINode>(instruction) ||
          llvm::isa<llvm::DbgInfoIntrinsic>(instruction))
        continue;
      operands.clear();
      for (const llvm::Use &operand : instruction.operands())
        operands.push_back(&operand);
      std::vector<ValueID> definitions;
      auto found = result.ValueIDs.find(&instruction);
      if (found != result.ValueIDs.end()) {
        if (llvm::isa<llvm::CallBrInst>(instruction))
          throw std::invalid_argument(
              "UseTraceSSA: tracked non-void callbr results are unsupported; "
              "their edge availability differs across LLVM versions");
        if (!llvm::isa<llvm::InvokeInst>(instruction))
          definitions.push_back(found->second);
      }
      result.InstructionSites.try_emplace(
          &instruction,
          addSite(blockID, InvalidID,
                  sharedLabels ? sharedLabels->get(instruction)
                               : instructionText(instruction, slots),
                  operands, std::move(definitions)));
      if (found != result.ValueIDs.end() &&
          llvm::isa<llvm::InvokeInst>(instruction)) {
        // LLVM defines the result on the normal edge, before phi operand uses.
        program.addEdgeOperation(firstEdgeID.lookup(&block),
                                 "invoke result " + valueName(instruction, slots), {},
                                 {found->second});
      }
    }
  }

  // A comparison is not a sanitizer. Record facts only on the branch edge
  // that establishes them, before the incoming PHI operand batch.
  if (options.recordNullGuards) {
    for (EdgeID edge = 0; edge < result.Edges.size(); ++edge) {
      const auto &desc = result.Edges[edge];
      const auto *branch = llvm::dyn_cast<llvm::BranchInst>(desc.from->getTerminator());
      if (!branch || !branch->isConditional()) continue;
      const auto *compare = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
      if (!compare || (compare->getPredicate() != llvm::CmpInst::ICMP_EQ &&
                       compare->getPredicate() != llvm::CmpInst::ICMP_NE)) continue;
      const llvm::Value *pointer = nullptr;
      if (llvm::isa<llvm::ConstantPointerNull>(compare->getOperand(0)))
        pointer = compare->getOperand(1);
      else if (llvm::isa<llvm::ConstantPointerNull>(compare->getOperand(1)))
        pointer = compare->getOperand(0);
      if (!pointer) continue;
      auto found = result.ValueIDs.find(pointer);
      if (found == result.ValueIDs.end()) continue;
      bool truth = desc.successorIndex == 0;
      bool nonnull = (compare->getPredicate() == llvm::CmpInst::ICMP_NE) == truth;
      SiteID site = program.addEdgeOperation(edge,
          std::string("assume ") + valueName(*pointer, slots) +
              (nonnull ? " != null" : " == null"),
          {found->second});
      result.NullGuards.push_back({edge, site, found->second, nonnull});
    }
  }

  // Existing LLVM phi operands execute on their incoming edges. All phi reads
  // on one edge form a parallel batch, avoiding a fabricated ordering between
  // parallel phi assignments. Their output SSA values remain distinct roots.
  llvm::DenseMap<std::pair<const llvm::BasicBlock *, const llvm::BasicBlock *>,
                 unsigned>
      edgeOccurrence;
  for (EdgeID edge = 0; edge < result.Edges.size(); ++edge) {
    const LLVMEdge &llvmEdge = result.Edges[edge];
    if (!llvm::isa<llvm::PHINode>(llvmEdge.to->front()))
      continue;
    unsigned occurrence = edgeOccurrence[{llvmEdge.from, llvmEdge.to}]++;
    operands.clear();
    for (const llvm::Instruction &instruction : *llvmEdge.to) {
      const auto *phi = llvm::dyn_cast<llvm::PHINode>(&instruction);
      if (!phi) break;
      unsigned seen = 0;
      bool matched = false;
      for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i)
        if (phi->getIncomingBlock(i) == llvmEdge.from && seen++ == occurrence) {
          operands.push_back(&phi->getOperandUse(i));
          matched = true;
          break;
        }
      if (!matched)
        throw std::invalid_argument("UseTraceSSA: phi/CFG edge multiplicity mismatch");
    }
    if (!operands.empty())
      addSite(InvalidID, edge, "parallel incoming phi operands", operands, {});
  }
  result.History = Graph::build(std::move(program));
  return result;
}

// ---------------------------------------------------------------------------
// TraceFlowGraph integration (formerly LLVMFlow.cpp)
// ---------------------------------------------------------------------------

LLVMHistoryResult appendLLVMHistory(TraceFlowGraph &graph, FunctionID id,
                                    const llvm::Function &function,
                                    LLVMHistoryOptions options) {
  auto history = LLVMHistoryBuilder::build(function, options);
  graph.addHistory(id, function.getName().str(), history.graph());
  const HistoryLayer &layer = graph.layer(id);
  for (const auto &guard : history.nullGuards())
    if (const UseVersion *u = layer.history.use(guard.site, guard.value))
      graph.annotate(layer.versions[u->after],
                     guard.nonnull ? Event::NonNull : Event::IsNull);
  return history;
}
void appendLLVMScalarTransfers(TraceFlowGraph &graph, FunctionID id,
                                const LLVMHistoryResult &history,
                                bool includePointerResults) {
  const HistoryLayer &layer = graph.layer(id);
  for (const auto &block : history.function()) for (const auto &inst : block) {
    if (inst.getType()->isVoidTy() ||
        (!includePointerResults && inst.getType()->isPointerTy()) ||
        llvm::isa<llvm::LoadInst>(inst) || llvm::isa<llvm::StoreInst>(inst) ||
        llvm::isa<llvm::CallBase>(inst) || llvm::isa<llvm::AtomicRMWInst>(inst) ||
        llvm::isa<llvm::AtomicCmpXchgInst>(inst) || llvm::isa<llvm::VAArgInst>(inst)) continue;
    auto definition = history.definition(inst);
    if (definition == InvalidID) continue;
    const FlowNodeID toNode = layer.versions[definition];
    for (const auto &operand : inst.operands()) for (const auto &use : history.uses(operand)) {
      FlowEdge edge;
      edge.from = layer.versions[use.history.after];
      edge.to = toNode;
      bool dependence = llvm::isa<llvm::AllocaInst>(inst) ||
                        (llvm::isa<llvm::SelectInst>(inst) && operand.getOperandNo() == 0);
      edge.kind = dependence ? FlowKind::Dependence : FlowKind::Direct;
      graph.addEdge(std::move(edge));
    }
  }
}

} // namespace usetracessa
} // namespace lotus
