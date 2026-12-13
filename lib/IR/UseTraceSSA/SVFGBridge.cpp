#include "IR/UseTraceSSA/SVFGBridge.h"

#include "IR/UseTraceSSA/InstructionLabels.h"
#include "IR/UseTraceSSA/TemporalHistory.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <map>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

namespace lotus {
namespace usetracessa {
namespace {

using NativeNode = analysis::SVFGNode;
using NativeEdge = analysis::SVFGEdge;

class PhaseTimer {
  using Clock = std::chrono::steady_clock;
  const NativeHistoryOptions &Options;
  Clock::time_point Start = Clock::now();

public:
  explicit PhaseTimer(const NativeHistoryOptions &options) : Options(options) {}
  void finish(const char *name) {
    if (!Options.phaseTiming)
      return;
    auto end = Clock::now();
    Options.phaseTiming(
        name, std::chrono::duration<double, std::milli>(end - Start).count());
    Start = Clock::now();
  }
};

struct Placement {
  BlockID block = InvalidID;
  EdgeID edge = InvalidID;
  std::size_t position = 0;
};

struct Layout {
  FunctionLayout function;
  llvm::DenseMap<const llvm::BasicBlock *, BlockID> blocks;
  std::vector<const llvm::BasicBlock *> nativeBlocks;
  llvm::DenseMap<const llvm::Instruction *, SiteID> before, returned, after;
  llvm::DenseMap<const llvm::BasicBlock *, SiteID> phi;
  llvm::DenseMap<std::pair<const llvm::BasicBlock *, unsigned>, EdgeID> edges;
  std::vector<Placement> placements;
  llvm::DenseMap<const llvm::BasicBlock *,
                 llvm::SmallVector<std::pair<const llvm::BasicBlock *, unsigned>, 4>>
      incomingEdges;
  SiteID exit = InvalidID;

  void recordPlacement(SiteID site, Placement placement) {
    if (placements.size() <= site)
      placements.resize(site + 1);
    placements[site] = placement;
  }
};

const llvm::Function *owner(const NativeNode &node) {
  if (const auto *function = node.getFunction()) return function;
  if (const auto *instruction = node.getInstruction()) return instruction->getFunction();
  if (const auto *call = node.getCallSite()) return call->getFunction();
  if (const auto *value = llvm::dyn_cast_or_null<llvm::Instruction>(node.getValue()))
    return value->getFunction();
  return nullptr;
}

const llvm::Instruction *anchor(const NativeNode &node) {
  if (const auto *instruction = node.getInstruction()) return instruction;
  if (const auto *load = llvm::dyn_cast<analysis::LoadMuSVFGNode>(&node))
    return load->getLoadInst();
  if (const auto *store = llvm::dyn_cast<analysis::StoreChiSVFGNode>(&node))
    return store->getStoreInst();
  if (const auto *call = node.getCallSite()) return call;
  return llvm::dyn_cast_or_null<llvm::Instruction>(node.getValue());
}

bool expectedEntry(const NativeNode &node) {
  using analysis::SVFGK;
  switch (node.getNodeKind()) {
  case SVFGK::FormalParm:
  case SVFGK::FormalIn:
  case SVFGK::EntryChi:
  case SVFGK::VarArg:
  case SVFGK::NullPtr:
    return true;
  default:
    return llvm::isa_and_nonnull<llvm::GlobalValue>(node.getValue());
  }
}

Layout makeLayout(const llvm::Function &function, FunctionID id,
                  const detail::InstructionLabels &labels) {
  Layout layout;
  layout.function.id = id;
  layout.function.name = function.getName().str();
  Program &program = layout.function.control;
  auto addBlockSite = [&](BlockID block, std::string label) {
    SiteID site = program.addOperation(block, std::move(label));
    layout.recordPlacement(
        site, Placement{block, InvalidID,
                        program.blocks()[block].operations.size() - 1});
    return site;
  };
  layout.blocks.reserve(function.size());
  layout.nativeBlocks.reserve(function.size());
  layout.phi.reserve(function.size());
  for (const auto &block : function) {
    layout.blocks.try_emplace(&block, program.addBlock(block.getName().str()));
    layout.nativeBlocks.push_back(&block);
  }
  for (const auto &block : function) {
    const auto *terminator = block.getTerminator();
    const BlockID fromID = layout.blocks.lookup(&block);
    for (unsigned index = 0; index < terminator->getNumSuccessors(); ++index) {
      const auto *successor = terminator->getSuccessor(index);
      EdgeID edge = program.addEdge(fromID, layout.blocks.lookup(successor),
                                    "successor " + std::to_string(index));
      layout.edges.try_emplace(std::make_pair(&block, index), edge);
    }
  }
  BlockID exit = program.addBlock("usetracessa.exit");
  for (const auto &block : function)
    if (llvm::isa<llvm::ReturnInst>(block.getTerminator()))
      program.addEdge(layout.blocks.lookup(&block), exit, "return");
  for (const auto &block : function) {
    BlockID current = layout.blocks.lookup(&block);
    layout.phi.try_emplace(&block, addBlockSite(current, "phi definitions"));
    for (const auto &instruction : block) {
      if (llvm::isa<llvm::PHINode>(instruction)) continue;
      const std::string &description = labels.get(instruction);
      layout.before.try_emplace(&instruction,
                                addBlockSite(current, "before " + description));
      if (llvm::isa<llvm::CallBase>(instruction))
        layout.returned.try_emplace(
            &instruction, addBlockSite(current, "returned " + description));
      layout.after.try_emplace(&instruction,
                               addBlockSite(current, "after " + description));
    }
  }
  layout.exit = addBlockSite(exit, "function exit");
  return layout;
}

struct ResourceProperty {
  Event events;
  Event sources;
  Event required;
  bool exits;
};

ResourceProperty resourceProperty(NativeHistoryMode mode) {
  const Event heap = Event::Allocate | Event::Release;
  switch (mode) {
  case NativeHistoryMode::DoubleFree: return {heap, heap, Event::Release, false};
  case NativeHistoryMode::UseAfterFree:
    return {heap | Event::Dereference, heap, Event::Release, false};
  case NativeHistoryMode::MemoryLeak:
    return {heap | Event::Escape, Event::Allocate, Event::Allocate, true};
  case NativeHistoryMode::FileLeak:
    return {Event::Open | Event::Close | Event::Escape, Event::Open, Event::Open, true};
  case NativeHistoryMode::Full:
    return {heap | Event::Dereference | Event::Open | Event::Close,
            Event::None, Event::None, true};
  }
  throw std::invalid_argument("UseTraceSSA: invalid native history mode");
}

Event resourceEvent(const llvm::Instruction &instruction, const ResourceProperty &property) {
  if (hasEvent(property.events, Event::Escape))
    if (const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&instruction))
      if (ret->getReturnValue() && ret->getReturnValue()->getType()->isPointerTy())
        return Event::Escape;
  if (hasEvent(property.events, Event::Dereference) &&
      (llvm::isa<llvm::LoadInst>(instruction) ||
       llvm::isa<llvm::StoreInst>(instruction)))
    return Event::Dereference;
  const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
  const auto *callee = call ? call->getCalledFunction() : nullptr;
  if (!callee) return Event::None;
  auto name = callee->getName();
  Event event = Event::None;
  if (name == "free" && call->arg_size()) event = Event::Release;
  else if ((name == "malloc" || name == "calloc") && call->getType()->isPointerTy())
    event = Event::Allocate;
  else if (name == "fopen" && call->getType()->isPointerTy()) event = Event::Open;
  else if (name == "fclose" && call->arg_size()) event = Event::Close;
  return hasEvent(property.events, event) ? event : Event::None;
}

bool structuralCall(const llvm::Instruction &instruction) {
  const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
  if (!call) return false;
  const auto *callee = call->getCalledFunction();
  // Internal calls retain their control/return behavior even when the callee
  // has no resource event. Unknown calls retain a conservative placeholder.
  if (!callee || !callee->isDeclaration()) return true;
  if (callee->isIntrinsic()) return false;
  auto name = callee->getName();
  return name != "free" && name != "malloc" && name != "calloc" &&
         name != "fopen" && name != "fclose";
}

struct ResourcePlan {
  explicit ResourcePlan(ResourceProperty prop) : property(prop) {}
  ResourceProperty property;
  bool hasRequired = false;
  ObjectSet universe = ObjectSet::unknown();
  std::vector<std::pair<const llvm::Instruction *, GuardedEventEffect>> effectList = {};
  llvm::DenseMap<const llvm::Instruction *, std::size_t> effectIndex;
  std::vector<const llvm::CallBase *> calls = {};
  std::vector<std::string> issues = {};
  void addEffect(const llvm::Instruction *inst, GuardedEventEffect effect) {
    if (effectIndex.try_emplace(inst, effectList.size()).second)
      effectList.emplace_back(inst, std::move(effect));
  }
  bool hasEffect(const llvm::Instruction *inst) const {
    return effectIndex.count(inst) != 0;
  }
  bool keeps(const llvm::Instruction &instruction) const {
    return hasEffect(&instruction) || structuralCall(instruction);
  }
};

Layout makeResourceLayout(const llvm::Function &function, FunctionID id,
                          const ResourcePlan &plan, const detail::InstructionLabels &labels) {
  Layout layout;
  layout.function.id = id;
  layout.function.name = function.getName().str();
  Program &program = layout.function.control;
  // Contract empty single-successor blocks before expanding CFG edges for SSA.
  // Keep all event/call sites, branches, terminal blocks and the external
  // entry. An all-empty cycle gets a representative self-loop, never a return
  // port.
  std::vector<const llvm::BasicBlock *> blocks;
  blocks.reserve(function.size());
  llvm::DenseMap<const llvm::BasicBlock *, ID> numbers;
  numbers.reserve(function.size());
  for (const auto &block : function) {
    numbers[&block] = static_cast<ID>(blocks.size());
    blocks.push_back(&block);
  }
  std::vector<BlockID> resolved(blocks.size(), InvalidID);
  std::vector<std::uint8_t> visiting(blocks.size(), 0);
  auto retain = [&](ID index) {
    const auto *block = blocks[index];
    auto blockId = program.addBlock(block->getName().str());
    layout.blocks.try_emplace(block, blockId);
    layout.nativeBlocks.push_back(block);
    resolved[index] = blockId;
  };
  for (ID index = 0; index < blocks.size(); ++index) {
    const auto &block = *blocks[index];
    bool keep = index == 0 || block.getTerminator()->getNumSuccessors() != 1;
    if (!keep) {
      for (const auto &instruction : block) {
        if (plan.keeps(instruction)) {
          keep = true;
          break;
        }
      }
    }
    if (keep)
      retain(index);
  }
  llvm::SmallVector<ID, 16> path;
  for (ID index = 0; index < blocks.size(); ++index) {
    if (resolved[index] != InvalidID)
      continue;
    path.clear();
    ID current = index;
    while (resolved[current] == InvalidID && !visiting[current]) {
      visiting[current] = 1;
      path.push_back(current);
      current =
          numbers.lookup(blocks[current]->getTerminator()->getSuccessor(0));
    }
    if (resolved[current] == InvalidID)
      retain(current);
    const BlockID target = resolved[current];
    for (auto member : path) {
      resolved[member] = target;
      visiting[member] = 0;
    }
  }
  for (const auto *block : layout.nativeBlocks) {
    const auto *terminator = block->getTerminator();
    const BlockID fromID = layout.blocks.lookup(block);
    for (unsigned successor = 0; successor < terminator->getNumSuccessors(); ++successor)
      program.addEdge(
          fromID,
          resolved[numbers.lookup(terminator->getSuccessor(successor))]);
  }
  for (const auto *block : layout.nativeBlocks) {
    BlockID current = layout.blocks.lookup(block);
    for (const auto &instruction : *block) {
      if (!plan.keeps(instruction)) continue;
      bool dereference = llvm::isa<llvm::LoadInst>(instruction) ||
                         llvm::isa<llvm::StoreInst>(instruction);
      SiteID returned = InvalidID;
      if (structuralCall(instruction) && plan.hasEffect(&instruction))
        returned = program.addOperation(current, "returned " + labels.get(instruction));
      SiteID site = program.addOperation(current,
                           std::string(dereference ? "before " : "after ") +
                           labels.get(instruction));
      if (dereference) layout.before.try_emplace(&instruction, site);
      else {
        layout.after.try_emplace(&instruction, site);
        layout.returned.try_emplace(&instruction, returned == InvalidID ? site : returned);
      }
    }
  }
  return layout;
}

SiteID definitionSite(const NativeNode &node, const Layout &layout) {
  using analysis::SVFGK;
  switch (node.getNodeKind()) {
  case SVFGK::FormalParm:
  case SVFGK::FormalIn:
  case SVFGK::EntryChi:
  case SVFGK::VarArg:
    return InvalidID;
  case SVFGK::FormalOut:
  case SVFGK::FormalRet:
  case SVFGK::RetMu:
    return layout.exit;
  default:
    break;
  }
  if (const auto *instruction = anchor(node)) {
    if (llvm::isa<llvm::PHINode>(instruction))
      return layout.phi.lookup(instruction->getParent());
    bool before = node.getNodeKind() == SVFGK::LoadMu ||
                  node.getNodeKind() == SVFGK::ActualIn ||
                  node.getNodeKind() == SVFGK::ActualParm ||
                  node.getNodeKind() == SVFGK::CallMu;
    if (node.getNodeKind() == SVFGK::ActualRet ||
        node.getNodeKind() == SVFGK::ActualOut ||
        node.getNodeKind() == SVFGK::CallChi)
      return layout.returned.lookup(instruction);
    return before ? layout.before.lookup(instruction)
                  : layout.after.lookup(instruction);
  }
  if (const auto *icfg = node.getICFGNode()) {
    if (const auto *block = icfg->getBasicBlock()) {
      auto found = layout.phi.find(block);
      if (found != layout.phi.end()) return found->second;
    }
  }
  // Constants and global addresses have no instruction definition.
  return InvalidID;
}

void phiConsumers(const NativeNode &from, const NativeNode &to, Layout &layout,
                  llvm::SmallVectorImpl<SiteID> &result) {
  const auto *phi = llvm::dyn_cast_or_null<llvm::PHINode>(to.getInstruction());
  if (!phi) return;
  const llvm::Value *fromVal = from.getValue();
  const llvm::BasicBlock *phiBB = phi->getParent();
  llvm::SmallDenseMap<const llvm::BasicBlock *, unsigned, 4> predCount;
  for (unsigned index = 0, n = phi->getNumIncomingValues(); index < n; ++index) {
    const auto *predecessor = phi->getIncomingBlock(index);
    unsigned occurrence = predCount[predecessor]++;
    if (phi->getIncomingValue(index) != fromVal) continue;
    unsigned seen = 0;
    const auto *terminator = predecessor->getTerminator();
    for (unsigned successor = 0, ns = terminator->getNumSuccessors();
         successor < ns; ++successor) {
      if (terminator->getSuccessor(successor) != phiBB) continue;
      if (seen++ != occurrence) continue;
      EdgeID edge = layout.edges.lookup({predecessor, successor});
      SiteID site = layout.function.control.addEdgeOperation(edge, "phi input");
      layout.recordPlacement(
          site, Placement{InvalidID, edge,
                          layout.function.control.edges()[edge].operations.size() - 1});
      result.push_back(site);
      break;
    }
  }
}

void memoryPhiConsumers(const NativeNode &from, const NativeNode &to,
                        Layout &layout, llvm::SmallVectorImpl<SiteID> &result) {
  const auto *phi = llvm::dyn_cast<analysis::MSSAPhiSVFGNode>(&to);
  const auto *icfg = to.getICFGNode();
  const auto *block = icfg ? icfg->getBasicBlock() : nullptr;
  if (!phi || !block) return;
  auto incIt = layout.incomingEdges.find(block);
  if (incIt == layout.incomingEdges.end()) {
    auto &vec = layout.incomingEdges[block];
    for (const auto *predecessor : llvm::predecessors(block)) {
      const auto *terminator = predecessor->getTerminator();
      for (unsigned successor = 0, ns = terminator->getNumSuccessors();
           successor < ns; ++successor)
        if (terminator->getSuccessor(successor) == block)
          vec.emplace_back(predecessor, successor);
    }
    incIt = layout.incomingEdges.find(block);
  }
  const auto &incoming = incIt->second;
  for (auto it = phi->opVerBegin(); it != phi->opVerEnd(); ++it) {
    if (it->second.memReg != from.getMemReg() ||
        it->second.version != from.getSSAVersion() || it->first >= incoming.size())
      continue;
    EdgeID edge = layout.edges.lookup(incoming[it->first]);
    SiteID site = layout.function.control.addEdgeOperation(edge, "memory phi input");
    layout.recordPlacement(
        site, Placement{InvalidID, edge,
                        layout.function.control.edges()[edge].operations.size() - 1});
    result.push_back(site);
  }
}

bool dominatesUse(const Layout &layout, const llvm::DominatorTree &dominators,
                  SiteID definition, SiteID consumer) {
  if (definition == InvalidID) return true;
  Placement from = layout.placements[definition];
  Placement to = layout.placements[consumer];
  if (from.edge != InvalidID)
    return from.edge == to.edge && from.position < to.position;
  if (to.edge != InvalidID) {
    BlockID predecessor = layout.function.control.edges()[to.edge].from;
    if (from.block == predecessor) return true;
    to.block = predecessor;
  } else if (from.block == to.block) {
    return from.position < to.position;
  }
  const llvm::BasicBlock *source = from.block < layout.nativeBlocks.size() ?
                                     layout.nativeBlocks[from.block] : nullptr;
  const llvm::BasicBlock *target = to.block < layout.nativeBlocks.size() ?
                                     layout.nativeBlocks[to.block] : nullptr;
  return source && target && dominators.dominates(source, target);
}

ObjectSet resourceObjects(const analysis::SVFG &svfg, const llvm::Value *pointer) {
  const auto &pointsTo = svfg.getObjectIds(pointer);
  if (pointsTo.empty()) return ObjectSet::unknown();
  std::vector<ObjectID> objects;
  objects.reserve(pointsTo.size());
  for (auto object : pointsTo) {
    if (svfg.isUnknownObject(object)) return ObjectSet::unknown();
    objects.push_back(object);
  }
  return ObjectSet::known(std::move(objects));
}

ResourcePlan planResources(const analysis::SVFG &svfg, const llvm::Module &module,
                           NativeHistoryMode mode) {
  ResourcePlan plan{resourceProperty(mode)};
  plan.hasRequired = mode == NativeHistoryMode::Full;
  llvm::DenseSet<const llvm::Function *> called;
  llvm::DenseMap<const llvm::Instruction *, ObjectID> synthetic;
  ObjectID nextSynthetic = ObjectID(1) << 63;
  std::vector<std::pair<const llvm::Instruction *, Event>> eventSites;
  for (const auto &function : module) {
    for (const auto &block : function) {
      for (const auto &instruction : block) {
        const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        const auto *callee = call ? call->getCalledFunction() : nullptr;
        if (call) {
          plan.calls.push_back(call);
          if (!callee || (callee->isDeclaration() && !callee->isIntrinsic()))
            plan.issues.push_back("call in " + function.getName().str() +
                                  " has no complete native effect model");
        }
        if (callee && !callee->isDeclaration()) called.insert(callee);
        auto event = resourceEvent(instruction, plan.property);
        if (event != Event::None)
          eventSites.emplace_back(&instruction, event);
        if (mode != NativeHistoryMode::Full && plan.property.exits &&
            hasEvent(event, plan.property.sources))
          synthetic.try_emplace(&instruction, nextSynthetic++);
      }
    }
  }
  auto directAcquisition = [](const llvm::Value *pointer, llvm::StringRef name) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(pointer->stripPointerCasts());
    const auto *callee = call ? call->getCalledFunction() : nullptr;
    return callee && callee->getName() == name;
  };
  llvm::DenseMap<const llvm::Value *, ObjectSet> objectGuards;
  llvm::DenseMap<const llvm::Value *, ObjectSet> projectedGuards;
  auto effectFor = [&](const llvm::Instruction &instruction, Event event) {
    const llvm::Value *pointer = nullptr;
    Certainty certainty = Certainty::May;
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction))
      pointer = load->getPointerOperand();
    else if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction))
      pointer = store->getPointerOperand();
    else if (const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&instruction)) {
      pointer = ret->getReturnValue(); certainty = Certainty::Must;
    } else {
      const auto &call = llvm::cast<llvm::CallBase>(instruction);
      pointer = hasEvent(event, Event::Allocate | Event::Open) ? &instruction :
                                                               call.getArgOperand(0);
      if ((mode == NativeHistoryMode::MemoryLeak && event == Event::Release &&
           (directAcquisition(pointer, "malloc") || directAcquisition(pointer, "calloc"))) ||
          (mode == NativeHistoryMode::FileLeak && event == Event::Close &&
           directAcquisition(pointer, "fopen")))
        certainty = Certainty::Must;
    }
    bool project =
        !hasEvent(event, plan.property.sources) && !plan.universe.isUnknown();
    auto &cache = project ? projectedGuards : objectGuards;
    auto cached = cache.find(pointer);
    if (cached == cache.end()) {
      auto raw = objectGuards.find(pointer);
      auto objects = raw == objectGuards.end() ? resourceObjects(svfg, pointer)
                                               : raw->second;
      if (objects.isUnknown()) {
        const auto *site =
            llvm::dyn_cast<llvm::Instruction>(pointer->stripPointerCasts());
        auto fallback = synthetic.find(site);
        if (fallback != synthetic.end())
          objects = ObjectSet::known({fallback->second});
      }
      if (project && !objects.isUnknown()) {
        std::vector<ObjectID> relevant;
        const auto &objs = objects.objects();
        const auto &universe = plan.universe.objects();
        if (objs.size() * 8 < universe.size()) {
          relevant.reserve(objs.size());
          auto lo = universe.begin(), end = universe.end();
          for (ObjectID oid : objs) {
            lo = std::lower_bound(lo, end, oid);
            if (lo == end) break;
            if (*lo == oid) {
              relevant.push_back(oid);
              ++lo;
            }
          }
        } else {
          relevant.reserve(std::min(objs.size(), universe.size()));
          std::set_intersection(objs.begin(), objs.end(), universe.begin(),
                                universe.end(), std::back_inserter(relevant));
        }
        objects = ObjectSet::known(std::move(relevant));
      }
      cached = cache.try_emplace(pointer, std::move(objects)).first;
    }
    return GuardedEventEffect{event, cached->second, certainty};
  };

  std::vector<ObjectID> candidates;
  bool unknownSources = mode == NativeHistoryMode::Full;
  for (const auto &site : eventSites) {
    const auto &instruction = *site.first;
    auto event = site.second;
    if (!hasEvent(event, plan.property.sources))
      continue;
    auto effect = effectFor(instruction, event);
    plan.hasRequired |=
        hasEvent(event, plan.property.required) && !effect.objects.empty();
    unknownSources |= effect.objects.isUnknown();
    const auto &objs = effect.objects.objects();
    candidates.insert(candidates.end(), objs.begin(), objs.end());
    plan.addEffect(&instruction, std::move(effect));
  }
  if (!plan.hasRequired) return plan;
  if (!unknownSources) plan.universe = ObjectSet::known(std::move(candidates));

  for (const auto &site : eventSites) {
    const auto &instruction = *site.first;
    const auto &function = *instruction.getFunction();
    auto event = site.second;
    if (event == Event::None || hasEvent(event, plan.property.sources))
      continue;
    if (event == Event::Escape &&
        (called.count(&function) || function.hasAddressTaken()))
      continue;
    auto effect = effectFor(instruction, event);
    if (!effect.objects.empty())
      plan.addEffect(&instruction, std::move(effect));
  }
  return plan;
}

void appendTemporalFacts(
    SVFGHistoryResult &result, const analysis::SVFG &svfg,
    const std::vector<std::pair<const llvm::Function *, Layout>> &layoutList,
    const llvm::DenseMap<const llvm::Function *, std::size_t> &layoutIndex,
    FunctionID firstLayer, const ResourcePlan &plan,
    const NativeHistoryOptions &options) {
  PhaseTimer timer(options);
  std::vector<std::vector<TemporalEffect>> effects(layoutList.size());
  // Only event sites consume native provenance. A sparse resource check must
  // not allocate a tree entry for every instruction in a multi-million-node
  // SVFG.
  llvm::DenseMap<const llvm::Instruction *, NativeID> provenance;
  provenance.reserve(plan.effectList.size());
  for (const auto &effect : plan.effectList)
    provenance.try_emplace(effect.first, NoNativeID);
  if (!provenance.empty()) {
    for (const auto &item : svfg) {
      if (const auto *instruction = anchor(*item.second)) {
        auto it = provenance.find(instruction);
        if (it != provenance.end())
          it->second = std::min<NativeID>(it->second, item.second->getId());
      }
    }
  }
  for (const auto &entry : plan.effectList) {
    const auto *instruction = entry.first;
    const auto &effect = entry.second;
    std::size_t lIdx = layoutIndex.lookup(instruction->getFunction());
    const auto &layout = layoutList[lIdx].second;
    SiteID site = effect.events == Event::Dereference
                      ? layout.before.lookup(instruction)
                      : layout.after.lookup(instruction);
    auto native = provenance.find(instruction);
    effects[lIdx].push_back({site, effect.objects, effect.events,
        effect.certainty, native == provenance.end() ? NoNativeID : native->second});
  }
  std::vector<TemporalHistory> histories;
  histories.reserve(layoutList.size());
  timer.finish("usetracessa_provenance");
  for (std::size_t i = 0; i < layoutList.size(); ++i) {
    const Layout &layout = layoutList[i].second;
    auto history = TemporalHistory::append(
        result.graph, firstLayer++, layout.function.name + ".temporal",
        layout.function.control, effects[i], false);
    // A CFG sink such as unreachable/resume is not a normal return port.
    // Full layouts also have one explicit synthetic join of normal returns.
    const HistoryLayer &layer = result.graph.layer(history.id);
    for (auto exit = history.exits.begin(); exit != history.exits.end();) {
      bool normal = layout.function.control.blocks()[exit->first].name == "usetracessa.exit";
      if (exit->first < layout.nativeBlocks.size())
        normal = llvm::isa<llvm::ReturnInst>(
            layout.nativeBlocks[exit->first]->getTerminator());
      if (normal) {
        if (plan.property.exits) {
          if (const UseVersion *u = layer.history.use(exit->second, history.execution))
            result.graph.annotate(layer.versions[u->after], Event::Exit);
        }
        ++exit;
      } else {
        exit = history.exits.erase(exit);
      }
    }
    histories.push_back(std::move(history));
  }
  for (const auto &effect : plan.effectList) {
    const auto *instruction = effect.first;
    const auto &location = instruction->getDebugLoc();
    if (!location)
      continue;
    std::size_t lIdx = layoutIndex.lookup(instruction->getFunction());
    const auto &layout = layoutList[lIdx].second;
    const auto &history = histories[lIdx];
    SiteID site = effect.second.events == Event::Dereference
                      ? layout.before.lookup(instruction)
                      : layout.after.lookup(instruction);
    const HistoryLayer &layer = result.graph.layer(history.id);
    const UseVersion *u = layer.history.use(history.sites.at(site), history.execution);
    if (!u) continue;
    result.graph.setSourceLocation(layer.versions[u->after],
                                   location->getFilename().str() + ':' +
                                       std::to_string(location.getLine()) +
                                       ':' + std::to_string(location.getCol()));
  }
  timer.finish("usetracessa_history");
  for (const auto *call : plan.calls) {
    const auto *callee = call->getCalledFunction();
    if (!callee) continue;
    auto calleeIt = layoutIndex.find(callee);
    if (calleeIt == layoutIndex.end())
      continue;
    std::size_t callerIdx = layoutIndex.lookup(call->getFunction());
    const auto &caller = histories[callerIdx];
    SiteID site = layoutList[callerIdx].second.returned.lookup(call);
    if (!result.graph.layer(caller.id).history.use(caller.sites.at(site),
                                                   caller.execution))
      continue; // Unreachable CFG site.
    if (llvm::isa<llvm::InvokeInst>(call)) {
      result.graph.addIssue(
          "exceptional temporal call exits require edge-specific modeling");
      continue;
    }
    TemporalHistory::connectDirectCall(result.graph, caller, site,
                                       reinterpret_cast<std::uintptr_t>(call),
                                       histories[calleeIt->second]);
  }
  timer.finish("usetracessa_calls");
}

} // namespace

SVFGHistoryResult buildUseTraceSSAFromLotusSVFG(const analysis::SVFG &svfg,
                                                const llvm::Module &module,
                                                NativeHistoryMode mode,
                                                const NativeHistoryOptions &options) {
  SVFGConstructionInput input;
  std::vector<std::pair<const llvm::Function *, Layout>> layoutList;
  llvm::DenseMap<const llvm::Function *, std::size_t> layoutIndex;
  PhaseTimer timer(options);
  const auto plan = planResources(svfg, module, mode);
  timer.finish("usetracessa_plan");
  if (!plan.hasRequired) {
    SVFGHistoryResult result;
    result.graph.addIssue("required native source events are absent for the selected property");
    return result;
  }
  FunctionID nextFunction = 1;
  {
    detail::InstructionLabels labels(
        module,
        [&](const llvm::Instruction &instruction) {
          return mode == NativeHistoryMode::Full
                     ? !llvm::isa<llvm::PHINode>(instruction)
                     : plan.keeps(instruction);
        },
        options.instructionText);
    timer.finish("usetracessa_labels");
    for (const auto &function : module) {
      if (function.isDeclaration()) continue;
      layoutIndex.try_emplace(&function, layoutList.size());
      if (mode == NativeHistoryMode::Full)
        layoutList.emplace_back(&function, makeLayout(function, nextFunction++, labels));
      else
        layoutList.emplace_back(&function, makeResourceLayout(function, nextFunction++, plan, labels));
    }
  }
  timer.finish("usetracessa_layout");
  if (mode != NativeHistoryMode::Full) {
    SVFGHistoryResult result;
    appendTemporalFacts(result, svfg, layoutList, layoutIndex, 1, plan, options);
    for (const auto &issue : plan.issues)
      result.graph.addIssue(issue);
    if (!plan.universe.isUnknown())
      result.graph.setResourceUniverse(plan.universe.objects());
    return result;
  }

  std::vector<llvm::DominatorTree> dominators(layoutList.size());
  for (std::size_t i = 0; i < layoutList.size(); ++i)
    dominators[i].recalculate(*const_cast<llvm::Function *>(layoutList[i].first));

  FunctionLayout globals;
  globals.id = 0;
  globals.name = "module constants";
  globals.control.addBlock("entry");

  std::vector<const NativeNode *> nodes;
  for (const auto &item : svfg) nodes.push_back(item.second);
  std::sort(nodes.begin(), nodes.end(),
            [](const NativeNode *a, const NativeNode *b) { return a->getId() < b->getId(); });
  input.nodes.reserve(nodes.size());
  std::vector<const llvm::Function *> nodeOwners;
  std::vector<SiteID> nodeDefSites;
  nodeOwners.reserve(nodes.size());
  nodeDefSites.reserve(nodes.size());
  for (const NativeNode *node : nodes) {
    const llvm::Function *function = owner(*node);
    auto found = layoutIndex.find(function);
    LocatedSVFGNode located;
    located.id = node->getId();
    located.function = found == layoutIndex.end() ? 0 : layoutList[found->second].second.function.id;
    located.definitionSite = found == layoutIndex.end()
                                 ? InvalidID
                                 : definitionSite(*node, layoutList[found->second].second);
    located.label = "SVFG " + std::to_string(node->getId());
    nodeOwners.push_back(function);
    nodeDefSites.push_back(located.definitionSite);
    if (function && found == layoutIndex.end())
      input.issues.push_back("SVFG node " + std::to_string(node->getId()) +
                             " belongs to a function without a body");
    if (found != layoutIndex.end() && located.definitionSite == InvalidID &&
        !expectedEntry(*node))
      input.issues.push_back("SVFG node " + std::to_string(node->getId()) +
                             " has no precise definition site");
    if (!function && !expectedEntry(*node))
      input.issues.push_back("SVFG node " + std::to_string(node->getId()) +
                             " has no owning function");
    input.nodes.push_back(std::move(located));
  }

  input.issues = plan.issues;

  NativeID nextEdge = 1;
  std::vector<const NativeEdge *> edges;
  llvm::SmallVector<SiteID, 4> sites;
  for (std::size_t ni = 0; ni < nodes.size(); ++ni) {
    const NativeNode *node = nodes[ni];
    const llvm::Function *sourceFunction = nodeOwners[ni];
    const SiteID sourceDefSite = nodeDefSites[ni];
    const auto &outEdges = node->getOutEdges();
    if (outEdges.empty())
      continue;
    edges.assign(outEdges.begin(), outEdges.end());
    if (edges.size() > 1) {
      std::sort(edges.begin(), edges.end(), [](const NativeEdge *a, const NativeEdge *b) {
        return std::make_tuple(a->getDstNode()->getId(), a->getEdgeKind()) <
               std::make_tuple(b->getDstNode()->getId(), b->getEdgeKind());
      });
    }
    for (const NativeEdge *edge : edges) {
      const NativeNode &target = *edge->getDstNode();
      const llvm::Function *targetFunction = owner(target);
      auto layoutIt = layoutIndex.find(targetFunction);
      sites.clear();
      if (sourceFunction == targetFunction && layoutIt != layoutIndex.end()) {
        Layout &targetLayout = layoutList[layoutIt->second].second;
        phiConsumers(*node, target, targetLayout, sites);
        if (sites.empty()) memoryPhiConsumers(*node, target, targetLayout, sites);
        if (sites.empty() &&
            (llvm::isa_and_nonnull<llvm::PHINode>(target.getInstruction()) ||
             llvm::isa<analysis::MSSAPhiSVFGNode>(&target)))
          input.issues.push_back("SVFG edge into phi " +
                                 std::to_string(target.getId()) +
                                 " has no matched incoming CFG edge");
        if (sites.empty()) sites.push_back(definitionSite(target, targetLayout));
      } else {
        sites.push_back(InvalidID);
      }

      // Build the edge's ObjectSet once across all consumer sites.
      ObjectSet edgeObjects = ObjectSet::unknown();
      const auto &pts = edge->getPointsTo();
      if (!pts.empty()) {
        bool hasUnknown = false;
        for (auto object : pts) {
          if (svfg.isUnknownObject(object)) {
            hasUnknown = true;
            break;
          }
        }
        if (!hasUnknown) {
          std::vector<ObjectID> objVec(pts.begin(), pts.end());
          edgeObjects = ObjectSet::known(std::move(objVec));
        }
      }

      for (SiteID site : sites) {
        bool boundary = sourceFunction != targetFunction || site == InvalidID;
        bool nonDominating = false;
        if (!boundary &&
            !dominatesUse(layoutList[layoutIt->second].second,
                          dominators[layoutIt->second], sourceDefSite, site)) {
          input.issues.push_back("SVFG edge " + std::to_string(nextEdge) +
                                 " has a path-specific non-dominating source");
          boundary = true;
          nonDominating = true;
          site = InvalidID;
        }
        LocatedSVFGEdge located;
        located.id = nextEdge++;
        located.from = node->getId();
        located.to = target.getId();
        located.nativeKind = static_cast<std::uint64_t>(edge->getEdgeKind());
        located.consumerSite = site;
        located.boundary = boundary;
        if (edge->isThreadMHPEdge()) located.kind = FlowKind::Thread;
        else if (edge->isCallEdge()) located.kind = FlowKind::Call;
        else if (edge->isRetEdge()) located.kind = FlowKind::Return;
        else if (edge->isMemoryEdge() || edge->isIndirectEdge())
          located.kind = FlowKind::Memory;
        if (const auto *call = edge->getCallSite())
          located.callSite = reinterpret_cast<std::uintptr_t>(call);
        located.objects = edgeObjects;
        if (sourceFunction && targetFunction && sourceFunction != targetFunction &&
            located.kind != FlowKind::Call && located.kind != FlowKind::Return)
          input.issues.push_back("cross-function SVFG edge " +
                                 std::to_string(located.id) +
                                 " has no call/return context");
        if ((located.kind == FlowKind::Call || located.kind == FlowKind::Return) &&
            located.callSite == NoNativeID) {
          const auto *call = node->getCallSite() ? node->getCallSite() : target.getCallSite();
          if (call) located.callSite = reinterpret_cast<std::uintptr_t>(call);
          else {
            located.kind = FlowKind::Summary;
            input.issues.push_back("SVFG edge " + std::to_string(located.id) +
                                   " has no call-site context");
          }
        }
        if (site == InvalidID && sourceFunction == targetFunction && !nonDominating)
          input.issues.push_back("SVFG edge " + std::to_string(located.id) +
                                 " has no local consumer site");
        input.edges.push_back(std::move(located));
      }
    }
  }
  input.functions.reserve(1 + layoutList.size());
  input.functions.push_back(std::move(globals));
  for (const auto &item : layoutList) input.functions.push_back(item.second.function);
  timer.finish("usetracessa_native");
  auto result = SVFGImporter::build(input);
  timer.finish("usetracessa_import");
  appendTemporalFacts(result, svfg, layoutList, layoutIndex, nextFunction, plan, options);
  return result;
}

} // namespace usetracessa
} // namespace lotus
