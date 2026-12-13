#include "Utils/Graph/DotWriter.h"

#include "IR/ICFG/CallGraph.h"
#include "IR/ICFG/ICFG.h"
#include "IR/ICFG/ICFGEdge.h"
#include "IR/ICFG/ICFGNode.h"
#include "IR/SVFG/SVFG.h"
#include "IR/SVFG/SVFGEdge.h"
#include "IR/SVFG/SVFGNode.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/ModuleSlotTracker.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>

namespace lotus {
namespace utils {
namespace graphviz {
namespace {

/// Stream an escaped DOT string (without surrounding quotes) directly to `os`
/// using contiguous span writes with zero heap allocations.
void writeEscaped(llvm::raw_ostream &os, llvm::StringRef text) {
  std::size_t pos = 0;
  const std::size_t len = text.size();
  while (pos < len) {
    const std::size_t special = text.find_first_of("\\\"\n\r", pos);
    if (special == llvm::StringRef::npos) {
      os.write(text.data() + pos, len - pos);
      break;
    }
    if (special > pos)
      os.write(text.data() + pos, special - pos);
    switch (text[special]) {
    case '\\':
      os.write("\\\\", 2);
      break;
    case '"':
      os.write("\\\"", 2);
      break;
    case '\n':
      os.write("\\n", 2);
      break;
    case '\r':
      break;
    default:
      break;
    }
    pos = special + 1;
  }
}

void writeQuoted(llvm::raw_ostream &os, llvm::StringRef text) {
  os << '"';
  writeEscaped(os, text);
  os << '"';
}

void writeSanitizedClusterName(llvm::raw_ostream &os, llvm::StringRef name) {
  os << "\"cluster_";
  if (name.empty()) {
    os << "anon\"";
    return;
  }
  for (char c : name) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
      os << c;
    else
      os << '_';
  }
  os << '"';
}

void writeNodeAttributes(llvm::raw_ostream &os, const DotNode &node) {
  os << " [label=";
  writeQuoted(os, node.label);
  if (!node.shape.empty()) {
    os << ", shape=";
    writeQuoted(os, node.shape);
  }
  if (!node.style.empty()) {
    os << ", style=";
    writeQuoted(os, node.style);
  }
  if (!node.color.empty()) {
    os << ", color=";
    writeQuoted(os, node.color);
  }
  if (!node.tooltip.empty()) {
    os << ", tooltip=";
    writeQuoted(os, node.tooltip);
  }
  os << "]";
}

void writeEdgeAttributes(llvm::raw_ostream &os, const DotEdge &edge) {
  os << " [";
  bool first = true;
  auto attribute = [&](llvm::StringRef name, llvm::StringRef value) {
    if (value.empty())
      return;
    if (!first)
      os << ", ";
    os << name << "=";
    writeQuoted(os, value);
    first = false;
  };
  attribute("label", edge.label);
  attribute("style", edge.style);
  attribute("color", edge.color);
  attribute("tooltip", edge.tooltip);
  os << "]";
}

/// Format an LLVM Value/Instruction into `scratch` using an already-incorporated
/// ModuleSlotTracker (avoiding O(|F|) per-instruction re-scanning).
llvm::StringRef formatInstructionLabel(const llvm::Value *instruction,
                                       llvm::ModuleSlotTracker *mst,
                                       llvm::SmallVectorImpl<char> &scratch) {
  scratch.clear();
  if (!instruction)
    return {};
  llvm::raw_svector_ostream os(scratch);
  if (mst)
    instruction->print(os, *mst);
  else
    instruction->print(os);
  llvm::StringRef view(scratch.data(), scratch.size());
  while (!view.empty() && (view.front() == ' ' || view.front() == '\t'))
    view = view.drop_front();
  while (!view.empty() && (view.back() == '\n' || view.back() == '\r'))
    view = view.drop_back();
  constexpr std::size_t kMaxLength = 96;
  if (view.size() > kMaxLength) {
    const std::size_t offset = static_cast<std::size_t>(view.data() - scratch.data());
    if (offset > 0)
      std::memmove(scratch.data(), view.data(), kMaxLength);
    scratch.resize(kMaxLength);
    scratch.append({' ', ' ', ' '});
    scratch[kMaxLength] = '.';
    scratch[kMaxLength + 1] = '.';
    scratch[kMaxLength + 2] = '.';
    return llvm::StringRef(scratch.data(), kMaxLength + 3);
  }
  return view;
}

template <typename WriterFn>
bool streamToFile(llvm::StringRef path, std::string *error, WriterFn &&fn) {
  std::error_code ec;
  llvm::raw_fd_ostream file(path, ec, llvm::sys::fs::OF_Text);
  if (ec) {
    if (error)
      *error = ec.message();
    return false;
  }
  fn(file);
  file.close();
  if (file.has_error()) {
    if (error)
      *error = file.error().message();
    return false;
  }
  return true;
}

/// Pre-format all unique callsite instructions referenced by an ICFG in O(|F|)
/// per function (at most one ModuleSlotTracker::incorporateFunction per fn).
void buildICFGCallSiteTextCache(
    const std::vector<const ICFGNode *> &emittedNodes,
    const llvm::DenseSet<const ICFGNode *> *emittedSet,
    llvm::DenseMap<const llvm::Instruction *, std::string> &callSiteText) {
  llvm::DenseMap<const llvm::Function *,
                 llvm::SmallVector<const llvm::Instruction *, 8>>
      byFunc;
  const llvm::Module *mod = nullptr;

  auto registerInst = [&](const llvm::Instruction *inst) {
    if (!inst)
      return;
    if (!callSiteText.try_emplace(inst).second)
      return;
    const llvm::Function *fn = inst->getFunction();
    if (fn && !mod)
      mod = fn->getParent();
    byFunc[fn].push_back(inst);
  };

  for (const ICFGNode *node : emittedNodes) {
    if (const auto *cr = llvm::dyn_cast<CallRetBlockNode>(node))
      registerInst(cr->getCallSite());
    else if (const auto *cu = llvm::dyn_cast<CallUnwindBlockNode>(node))
      registerInst(cu->getCallSite());
    for (const ICFGEdge *edge : node->getOutEdges()) {
      if (!edge || !edge->getSrcNode() || !edge->getDstNode())
        continue;
      if (emittedSet && !emittedSet->count(edge->getDstNode()))
        continue;
      if (const llvm::Instruction *cs = edge->getCallSite())
        registerInst(cs);
    }
  }

  if (callSiteText.empty())
    return;

  std::unique_ptr<llvm::ModuleSlotTracker> mst;
  if (mod)
    mst = std::make_unique<llvm::ModuleSlotTracker>(mod, false);

  for (const auto &entry : byFunc) {
    const llvm::Function *fn = entry.first;
    if (mst && fn && fn->getParent() == mod)
      mst->incorporateFunction(*fn);
    for (const llvm::Instruction *inst : entry.second) {
      std::string &out = callSiteText[inst];
      llvm::raw_string_ostream os(out);
      if (mst && fn && fn->getParent() == mod)
        inst->print(os, *mst);
      else
        inst->print(os);
      os.flush();
    }
  }
}

void writeICFGNodeLabel(
    llvm::raw_ostream &os, const ICFGNode *node, bool simple,
    const llvm::DenseMap<const llvm::Instruction *, std::string> &csText) {
  if (simple) {
    os << '"' << node->getId() << '"';
    return;
  }
  os << '"';
  switch (node->getNodeKind()) {
  case ICFGNode::IntraBlock: {
    os << "IntraBlockNode ID: " << node->getId();
    if (const llvm::BasicBlock *bb = node->getBasicBlock()) {
      if (bb->hasName()) {
        os << ", Name: ";
        writeEscaped(os, bb->getName());
      }
    }
    break;
  }
  case ICFGNode::GlobalInitBlock:
    os << "GlobalInitBlockNode ID: " << node->getId();
    break;
  case ICFGNode::FunEntryBlock:
    os << "FunEntryBlockNode ID: " << node->getId();
    if (const llvm::Function *fn = node->getFunction()) {
      os << ", Function: ";
      writeEscaped(os, fn->getName());
    }
    break;
  case ICFGNode::FunExitBlock:
    os << "FunExitBlockNode ID: " << node->getId();
    if (const llvm::Function *fn = node->getFunction()) {
      os << ", Function: ";
      writeEscaped(os, fn->getName());
    }
    break;
  case ICFGNode::FunUnwindExitBlock:
    os << "FunUnwindExitBlockNode ID: " << node->getId();
    if (const llvm::Function *fn = node->getFunction()) {
      os << ", Function: ";
      writeEscaped(os, fn->getName());
    }
    break;
  case ICFGNode::CallRetBlock: {
    os << "CallRetBlockNode ID: " << node->getId();
    if (const llvm::Function *fn = node->getFunction()) {
      os << ", Function: ";
      writeEscaped(os, fn->getName());
    }
    const auto *cr = static_cast<const CallRetBlockNode *>(node);
    if (const llvm::Instruction *cs = cr->getCallSite()) {
      os << ", CallSite: ";
      auto it = csText.find(cs);
      if (it != csText.end())
        writeEscaped(os, it->second);
    }
    break;
  }
  case ICFGNode::CallUnwindBlock: {
    os << "CallUnwindBlockNode ID: " << node->getId();
    if (const llvm::Function *fn = node->getFunction()) {
      os << ", Function: ";
      writeEscaped(os, fn->getName());
    }
    const auto *cu = static_cast<const CallUnwindBlockNode *>(node);
    if (const llvm::Instruction *cs = cu->getCallSite()) {
      os << ", CallSite: ";
      auto it = csText.find(cs);
      if (it != csText.end())
        writeEscaped(os, it->second);
    }
    break;
  }
  default:
    writeEscaped(os, node->toString());
    break;
  }
  os << '"';
}

void writeICFGEdgeLabel(
    llvm::raw_ostream &os, const ICFGEdge *edge, bool simple,
    const llvm::DenseMap<const llvm::Instruction *, std::string> &csText) {
  if (simple) {
    os << '"' << edge->getEdgeKind() << '"';
    return;
  }
  os << '"';
  switch (edge->getEdgeKind()) {
  case ICFGEdge::IntraCF:
    os << "IntraCFGEdge: [" << edge->getDstID() << "<--" << edge->getSrcID()
       << "]\t";
    break;
  case ICFGEdge::CallCF:
  case ICFGEdge::RetCF:
  case ICFGEdge::ExcRetCF:
  case ICFGEdge::CallToRetCF: {
    if (edge->getEdgeKind() == ICFGEdge::CallCF)
      os << "CallCFGEdge  [";
    else if (edge->getEdgeKind() == ICFGEdge::RetCF)
      os << "RetCFGEdge  [";
    else if (edge->getEdgeKind() == ICFGEdge::ExcRetCF)
      os << "ExcRetCFGEdge [";
    else
      os << "CallToRetCFGEdge [";
    os << edge->getDstID() << "<--" << edge->getSrcID() << "]\t CallSite: ";
    if (const llvm::Instruction *cs = edge->getCallSite()) {
      auto it = csText.find(cs);
      if (it != csText.end())
        writeEscaped(os, it->second);
    }
    os << '\t';
    break;
  }
  default:
    writeEscaped(os, edge->toString());
    break;
  }
  os << '"';
}

void streamICFG(const ICFG &graph, llvm::raw_ostream &os,
                const DotOptions &options) {
  os << "digraph \"ICFG\" {\n";
  os << "  rankdir=TB;\n";
  os << "  label=\"Lotus ICFG\";\n";
  os << "  node [shape=box, fontname=\"Helvetica\"];\n";

  std::vector<const ICFGNode *> emittedNodes;
  emittedNodes.reserve(graph.getTotalNodeNum());
  llvm::DenseSet<const ICFGNode *> emittedSet;
  const bool filtering = (options.functionFilter != nullptr);
  if (filtering)
    emittedSet.reserve(graph.getTotalNodeNum());

  struct ICFGCluster {
    const llvm::Function *function;
    std::vector<const ICFGNode *> nodes;
  };
  std::vector<ICFGCluster> clusters;
  llvm::DenseMap<const llvm::Function *, std::size_t> clusterIndex;
  std::vector<const ICFGNode *> topLevelNodes;

  for (const auto &entry : graph) {
    const ICFGNode *node = entry.second;
    if (!node)
      continue;
    const llvm::Function *function = node->getFunction();
    if (filtering && function != options.functionFilter)
      continue;
    emittedNodes.push_back(node);
    if (filtering)
      emittedSet.insert(node);
    if (options.clusterByFunction && function) {
      auto [it, inserted] = clusterIndex.try_emplace(function, clusters.size());
      if (inserted) {
        clusters.push_back(ICFGCluster{function, {}});
      }
      clusters[it->second].nodes.push_back(node);
    } else {
      topLevelNodes.push_back(node);
    }
  }

  llvm::DenseMap<const llvm::Instruction *, std::string> csText;
  if (!options.simple) {
    buildICFGCallSiteTextCache(emittedNodes, filtering ? &emittedSet : nullptr,
                               csText);
  }

  for (const ICFGNode *node : topLevelNodes) {
    os << "  \"N" << node->getId() << "\" [label=";
    writeICFGNodeLabel(os, node, options.simple, csText);
    os << ", shape=\"box\"];\n";
  }

  for (const ICFGCluster &cluster : clusters) {
    os << "  subgraph ";
    writeSanitizedClusterName(os, cluster.function->getName());
    os << " {\n    label=";
    writeQuoted(os, cluster.function->getName().empty()
                        ? llvm::StringRef("<anonymous>")
                        : cluster.function->getName());
    os << ";\n";
    for (const ICFGNode *node : cluster.nodes) {
      os << "    \"N" << node->getId() << "\" [label=";
      writeICFGNodeLabel(os, node, options.simple, csText);
      os << ", shape=\"box\"];\n";
    }
    os << "  }\n";
  }

  for (const ICFGNode *node : emittedNodes) {
    for (const ICFGEdge *edge : node->getOutEdges()) {
      if (!edge || !edge->getSrcNode() || !edge->getDstNode())
        continue;
      if (filtering && (!emittedSet.count(edge->getSrcNode()) ||
                        !emittedSet.count(edge->getDstNode())))
        continue;
      os << "  \"N" << edge->getSrcNode()->getId() << "\" -> \"N"
         << edge->getDstNode()->getId() << "\" [label=";
      writeICFGEdgeLabel(os, edge, options.simple, csText);
      if (edge->isCallCFGEdge())
        os << ", color=\"darkgreen\"";
      else if (edge->isRetCFGEdge())
        os << ", color=\"darkred\"";
      else if (edge->isExcRetCFGEdge())
        os << ", color=\"orange\"";
      os << "];\n";
    }
  }

  os << "}\n";
}

void streamCFG(const llvm::Function &function, llvm::raw_ostream &os,
               const DotOptions &options) {
  const llvm::StringRef fnName = function.getName();
  os << "digraph ";
  if (fnName.empty()) {
    os << "\"CFG_anon\"";
  } else {
    os << "\"CFG_";
    writeEscaped(os, fnName);
    os << '"';
  }
  os << " {\n";
  os << "  rankdir=TB;\n";
  os << "  label=";
  writeQuoted(os, fnName.empty() ? llvm::StringRef("<anonymous>") : fnName);
  os << ";\n";
  os << "  node [shape=box, fontname=\"Helvetica\"];\n";

  const bool needTooltip = !options.simple && options.instructionText;
  std::unique_ptr<llvm::ModuleSlotTracker> mst;
  if (needTooltip && function.getParent()) {
    mst = std::make_unique<llvm::ModuleSlotTracker>(function.getParent(),
                                                    false);
    mst->incorporateFunction(function);
  }
  llvm::SmallString<128> scratch;

  llvm::DenseMap<const llvm::BasicBlock *, unsigned> ids;
  unsigned index = 0;
  for (const llvm::BasicBlock &block : function) {
    ids.try_emplace(&block, index);
    os << "  \"B" << index << "\" [label=";
    if (block.hasName()) {
      writeQuoted(os, block.getName());
    } else {
      os << "\"bb" << index << '"';
    }
    if (needTooltip) {
      if (const llvm::Instruction *terminator = block.getTerminator()) {
        const llvm::StringRef tip =
            formatInstructionLabel(terminator, mst.get(), scratch);
        if (!tip.empty()) {
          os << ", tooltip=";
          writeQuoted(os, tip);
        }
      }
    }
    os << "];\n";
    ++index;
  }

  for (const llvm::BasicBlock &block : function) {
    const unsigned srcId = ids.lookup(&block);
    const llvm::Instruction *terminator = block.getTerminator();
    if (!terminator)
      continue;

    if (const auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator)) {
      if (branch->isConditional()) {
        os << "  \"B" << srcId << "\" -> \"B"
           << ids.lookup(branch->getSuccessor(0)) << "\" [label=\"true\"];\n";
        os << "  \"B" << srcId << "\" -> \"B"
           << ids.lookup(branch->getSuccessor(1)) << "\" [label=\"false\"];\n";
      } else {
        os << "  \"B" << srcId << "\" -> \"B"
           << ids.lookup(branch->getSuccessor(0)) << "\" [];\n";
      }
      continue;
    }

    if (const auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(terminator)) {
      os << "  \"B" << srcId << "\" -> \"B"
         << ids.lookup(switchInst->getDefaultDest())
         << "\" [label=\"default\"];\n";
      for (const auto &caseHandle : switchInst->cases()) {
        scratch.clear();
        llvm::raw_svector_ostream caseOs(scratch);
        caseHandle.getCaseValue()->printAsOperand(caseOs, false);
        os << "  \"B" << srcId << "\" -> \"B"
           << ids.lookup(caseHandle.getCaseSuccessor()) << "\" [label=";
        writeQuoted(os, llvm::StringRef(scratch.data(), scratch.size()));
        os << "];\n";
      }
      continue;
    }

    for (const llvm::BasicBlock *successor : llvm::successors(&block)) {
      os << "  \"B" << srcId << "\" -> \"B" << ids.lookup(successor)
         << "\" [];\n";
    }
  }

  os << "}\n";
}

void streamCallGraph(const LTCallGraph &graph, llvm::raw_ostream &os,
                     const DotOptions &options) {
  os << "digraph \"CallGraph\" {\n";
  os << "  rankdir=TB;\n";
  os << "  label=\"Lotus call graph\";\n";
  os << "  node [shape=box, fontname=\"Helvetica\"];\n";

  llvm::DenseMap<const llvm::Function *, unsigned> ids;
  unsigned nextId = 0;
  const llvm::Module *mod = nullptr;

  auto emitFnNode = [&](const llvm::Function *function, unsigned id) {
    os << "  \"F" << id << "\" [label=";
    writeQuoted(os, (function && !function->getName().empty())
                        ? function->getName()
                        : llvm::StringRef("<anonymous>"));
    os << "];\n";
  };

  for (const auto &entry : graph) {
    const llvm::Function *function = entry.first;
    if (function && !mod)
      mod = function->getParent();
    auto [it, inserted] = ids.try_emplace(function, nextId);
    if (inserted) {
      ++nextId;
      emitFnNode(function, it->second);
    }
  }

  std::unique_ptr<llvm::ModuleSlotTracker> mst;
  if (!options.simple && mod)
    mst = std::make_unique<llvm::ModuleSlotTracker>(mod, false);
  llvm::SmallString<128> scratch;

  for (const auto &entry : graph) {
    const LTCallGraphNode *caller = entry.second.get();
    if (!caller)
      continue;
    const llvm::Function *callerFn = entry.first;
    const unsigned callerId = ids.lookup(callerFn);
    bool incorporated = false;

    for (const LTCallGraphNode::CallRecord &record : *caller) {
      const LTCallGraphNode *calleeNode = record.second;
      if (!calleeNode || !calleeNode->getFunction())
        continue;
      const llvm::Function *callee = calleeNode->getFunction();
      auto [it, inserted] = ids.try_emplace(callee, nextId);
      if (inserted) {
        ++nextId;
        emitFnNode(callee, it->second);
      }
      const unsigned calleeId = it->second;

      os << "  \"F" << callerId << "\" -> \"F" << calleeId << "\" [";
      bool first = true;
      if (options.simple) {
        os << "label=\"call\"";
        first = false;
      } else if (record.first) {
        if (mst && !incorporated && callerFn && callerFn->getParent() == mod) {
          mst->incorporateFunction(*callerFn);
          incorporated = true;
        }
        const llvm::StringRef label = formatInstructionLabel(
            record.first, incorporated ? mst.get() : nullptr, scratch);
        if (!label.empty()) {
          os << "label=";
          writeQuoted(os, label);
          first = false;
        }
      }
      if (!callee->isDeclaration()) {
        if (!first)
          os << ", ";
        os << "color=\"darkgreen\"";
      }
      os << "];\n";
    }
  }

  os << "}\n";
}

void writeSVFGNode(
    llvm::raw_ostream &os, const analysis::SVFGNode *node,
    llvm::StringRef indent, bool simple, llvm::StringRef functionDebug,
    const std::unordered_map<std::uint32_t, std::string> &callSiteDebugMap) {
  os << indent << "\"N" << node->getId() << "\" [label=\"";
  if (simple) {
    os << node->getId() << ':'
       << static_cast<std::uint32_t>(node->getNodeKind());
  } else {
    os << "ID: " << node->getId() << "\\nKind: "
       << static_cast<std::uint32_t>(node->getNodeKind());
    if (const llvm::Value *value = node->getValue()) {
      if (value->hasName()) {
        os << "\\nVal: ";
        writeEscaped(os, value->getName());
      }
    }
    if (!functionDebug.empty()) {
      os << "\\nFn: ";
      writeEscaped(os, functionDebug);
    }
    if (!callSiteDebugMap.empty()) {
      auto csIt = callSiteDebugMap.find(node->getId());
      if (csIt != callSiteDebugMap.end() && !csIt->second.empty()) {
        os << "\\nCS: ";
        writeEscaped(os, csIt->second);
      }
    }
  }
  os << "\", shape=\"box\"];\n";
}

void streamSVFG(const analysis::SVFG &graph, llvm::raw_ostream &os,
                const DotOptions &options) {
  os << "digraph \"SVFG\" {\n";
  os << "  rankdir=TB;\n";
  os << "  label=\"Lotus SVFG\";\n";
  os << "  node [shape=box, fontname=\"Helvetica\"];\n";

  const auto &fnDebugMap = graph.getNodeFunctionDebugMap();
  const auto &csDebugMap = graph.getNodeCallSiteDebugMap();
  const bool hasFnDebugMap = !fnDebugMap.empty();
  const bool filtering = (options.functionFilter != nullptr);

  auto resolveFnDebug = [&](const analysis::SVFGNode *node) -> llvm::StringRef {
    if (hasFnDebugMap) {
      auto it = fnDebugMap.find(node->getId());
      if (it != fnDebugMap.end() && !it->second.empty())
        return it->second;
    }
    if (const llvm::Function *fn = node->getFunction())
      return fn->getName();
    return {};
  };

  std::vector<const analysis::SVFGNode *> emittedNodes;
  emittedNodes.reserve(graph.getNumNodes());
  llvm::DenseSet<const analysis::SVFGNode *> emittedSet;
  if (filtering)
    emittedSet.reserve(graph.getNumNodes());

  struct SVFGCluster {
    std::string name;
    std::vector<const analysis::SVFGNode *> nodes;
  };
  std::vector<SVFGCluster> clusters;
  llvm::StringMap<std::size_t> clusterIndex;

  for (const auto &entry : graph) {
    const analysis::SVFGNode *node = entry.second;
    if (!node)
      continue;
    if (filtering && node->getFunction() != options.functionFilter)
      continue;
    emittedNodes.push_back(node);
    if (filtering)
      emittedSet.insert(node);

    const llvm::StringRef fnDebug = resolveFnDebug(node);
    if (options.clusterByFunction && !fnDebug.empty()) {
      auto [it, inserted] = clusterIndex.try_emplace(fnDebug, clusters.size());
      if (inserted) {
        clusters.push_back(SVFGCluster{fnDebug.str(), {}});
      }
      clusters[it->second].nodes.push_back(node);
    } else {
      writeSVFGNode(os, node, "  ", options.simple, fnDebug, csDebugMap);
    }
  }

  for (const SVFGCluster &cluster : clusters) {
    os << "  subgraph ";
    writeSanitizedClusterName(os, cluster.name);
    os << " {\n    label=";
    writeQuoted(os, cluster.name);
    os << ";\n";
    for (const analysis::SVFGNode *node : cluster.nodes) {
      writeSVFGNode(os, node, "    ", options.simple, cluster.name, csDebugMap);
    }
    os << "  }\n";
  }

  for (const analysis::SVFGNode *node : emittedNodes) {
    for (const analysis::SVFGEdge *edge : node->getOutEdges()) {
      if (!edge || !edge->getSrcNode() || !edge->getDstNode())
        continue;
      if (filtering && (!emittedSet.count(edge->getSrcNode()) ||
                        !emittedSet.count(edge->getDstNode())))
        continue;
      os << "  \"N" << edge->getSrcNode()->getId() << "\" -> \"N"
         << edge->getDstNode()->getId() << "\" [";
      bool first = true;
      if (options.simple) {
        os << "label=\"" << static_cast<std::uint32_t>(edge->getEdgeKind())
           << '"';
        first = false;
      } else {
        const std::string edgeStr = edge->toString();
        const bool hasCsDebug = edge->hasCallSiteDebug();
        if (!edgeStr.empty() || hasCsDebug) {
          os << "label=\"";
          writeEscaped(os, edgeStr);
          if (hasCsDebug) {
            os << "\\n";
            writeEscaped(os, edge->getCallSiteDebug());
          }
          os << '"';
          first = false;
        }
        if (edge->getWeight() == analysis::SVFGEdge::EdgeWeight::Many) {
          if (!first)
            os << ", ";
          os << "style=\"dashed\"";
          first = false;
        } else if (edge->isThreadMHPEdge()) {
          if (!first)
            os << ", ";
          os << "style=\"dotted\"";
          first = false;
        }
        if (edge->hasCallSite() || hasCsDebug) {
          if (!first)
            os << ", ";
          os << "color=\"darkgreen\"";
          first = false;
        }
        if (!edge->getPointsTo().empty()) {
          if (!first)
            os << ", ";
          os << "tooltip=\"pts=" << edge->getPointsTo().size() << '"';
        }
      }
      os << "];\n";
    }
  }

  os << "}\n";
}

} // namespace

std::string escapeLabel(llvm::StringRef text) {
  std::string result;
  result.reserve(text.size());
  std::size_t pos = 0;
  const std::size_t len = text.size();
  while (pos < len) {
    const std::size_t special = text.find_first_of("\\\"\n\r", pos);
    if (special == llvm::StringRef::npos) {
      result.append(text.data() + pos, len - pos);
      break;
    }
    if (special > pos)
      result.append(text.data() + pos, special - pos);
    switch (text[special]) {
    case '\\':
      result.append("\\\\", 2);
      break;
    case '"':
      result.append("\\\"", 2);
      break;
    case '\n':
      result.append("\\n", 2);
      break;
    case '\r':
      break;
    default:
      break;
    }
    pos = special + 1;
  }
  return result;
}

std::string quote(llvm::StringRef text) {
  std::string result;
  result.reserve(text.size() + 2);
  result.push_back('"');
  std::size_t pos = 0;
  const std::size_t len = text.size();
  while (pos < len) {
    const std::size_t special = text.find_first_of("\\\"\n\r", pos);
    if (special == llvm::StringRef::npos) {
      result.append(text.data() + pos, len - pos);
      break;
    }
    if (special > pos)
      result.append(text.data() + pos, special - pos);
    switch (text[special]) {
    case '\\':
      result.append("\\\\", 2);
      break;
    case '"':
      result.append("\\\"", 2);
      break;
    case '\n':
      result.append("\\n", 2);
      break;
    case '\r':
      break;
    default:
      break;
    }
    pos = special + 1;
  }
  result.push_back('"');
  return result;
}

DotGraph::DotGraph(std::string name, std::string rankdir)
    : name_(std::move(name)), rankdir_(std::move(rankdir)) {}

DotNode &DotGraph::addNode(std::string id, std::string label) {
  DotNode node;
  node.id = std::move(id);
  node.label = label.empty() ? node.id : std::move(label);
  nodes_.push_back(std::move(node));
  return nodes_.back();
}

DotEdge &DotGraph::addEdge(std::string source, std::string target,
                           std::string label) {
  DotEdge edge;
  edge.source = std::move(source);
  edge.target = std::move(target);
  edge.label = std::move(label);
  edges_.push_back(std::move(edge));
  return edges_.back();
}

DotSubgraph &DotGraph::addSubgraph(std::string name, std::string label) {
  DotSubgraph subgraph;
  subgraph.name = std::move(name);
  subgraph.label = std::move(label);
  subgraphs_.push_back(std::move(subgraph));
  return subgraphs_.back();
}

std::size_t DotGraph::nodeCount() const {
  std::size_t count = nodes_.size();
  for (const DotSubgraph &subgraph : subgraphs_)
    count += subgraph.nodes.size();
  return count;
}

std::string DotGraph::str() const {
  std::string text;
  text.reserve((nodeCount() + edgeCount()) * 64 + 128);
  llvm::raw_string_ostream os(text);
  write(os);
  os.flush();
  return text;
}

void DotGraph::write(llvm::raw_ostream &os) const {
  os << "digraph ";
  writeQuoted(os, name_);
  os << " {\n";
  os << "  rankdir=" << rankdir_ << ";\n";
  if (!label_.empty()) {
    os << "  label=";
    writeQuoted(os, label_);
    os << ";\n";
  }
  if (!nodeDefaults_.empty())
    os << "  node [" << nodeDefaults_ << "];\n";

  for (const DotNode &node : nodes_) {
    os << "  ";
    writeQuoted(os, node.id);
    writeNodeAttributes(os, node);
    os << ";\n";
  }

  for (const DotSubgraph &subgraph : subgraphs_) {
    os << "  subgraph ";
    writeQuoted(os, subgraph.name);
    os << " {\n";
    if (!subgraph.label.empty()) {
      os << "    label=";
      writeQuoted(os, subgraph.label);
      os << ";\n";
    }
    for (const DotNode &node : subgraph.nodes) {
      os << "    ";
      writeQuoted(os, node.id);
      writeNodeAttributes(os, node);
      os << ";\n";
    }
    os << "  }\n";
  }

  for (const DotEdge &edge : edges_) {
    os << "  ";
    writeQuoted(os, edge.source);
    os << " -> ";
    writeQuoted(os, edge.target);
    writeEdgeAttributes(os, edge);
    os << ";\n";
  }

  os << "}\n";
}

bool DotGraph::writeToFile(llvm::StringRef path, std::string *error) const {
  return streamToFile(path, error,
                      [this](llvm::raw_ostream &os) { write(os); });
}

bool writeICFGDot(const ICFG &graph, llvm::raw_ostream &os,
                  const DotOptions &options) {
  streamICFG(graph, os, options);
  return true;
}

bool writeICFGDot(const ICFG &graph, llvm::StringRef path,
                  const DotOptions &options, std::string *error) {
  return streamToFile(path, error, [&](llvm::raw_ostream &os) {
    streamICFG(graph, os, options);
  });
}

bool writeCallGraphDot(const LTCallGraph &graph, llvm::raw_ostream &os,
                       const DotOptions &options) {
  streamCallGraph(graph, os, options);
  return true;
}

bool writeCallGraphDot(const LTCallGraph &graph, llvm::StringRef path,
                       const DotOptions &options, std::string *error) {
  return streamToFile(path, error, [&](llvm::raw_ostream &os) {
    streamCallGraph(graph, os, options);
  });
}

bool writeCFGDot(const llvm::Function &function, llvm::raw_ostream &os,
                 const DotOptions &options) {
  streamCFG(function, os, options);
  return true;
}

bool writeCFGDot(const llvm::Function &function, llvm::StringRef path,
                 const DotOptions &options, std::string *error) {
  return streamToFile(path, error, [&](llvm::raw_ostream &os) {
    streamCFG(function, os, options);
  });
}

bool writeSVFGDot(const analysis::SVFG &graph, llvm::raw_ostream &os,
                  const DotOptions &options) {
  streamSVFG(graph, os, options);
  return true;
}

bool writeSVFGDot(const analysis::SVFG &graph, llvm::StringRef path,
                  const DotOptions &options, std::string *error) {
  return streamToFile(path, error, [&](llvm::raw_ostream &os) {
    streamSVFG(graph, os, options);
  });
}

namespace {

std::string normalizeFunctionName(llvm::StringRef name) {
  name = name.trim();
  if (name.size() >= 2 && name.front() == '"' && name.back() == '"')
    name = name.drop_front().drop_back();
  name.consume_front("@");
  return name.str();
}

} // namespace

bool writeSVFGDot(const analysis::SVFG &graph, const llvm::Module &module,
                  llvm::StringRef functionName, llvm::StringRef path,
                  const DotOptions &options, std::string *error) {
  DotOptions filtered = options;
  if (!functionName.empty()) {
    const llvm::Function *function =
        module.getFunction(normalizeFunctionName(functionName));
    if (!function || function->isDeclaration()) {
      if (error)
        *error = "unknown function definition '" + functionName.str() + "'";
      return false;
    }
    filtered.functionFilter = function;
  }
  return writeSVFGDot(graph, path, filtered, error);
}

} // namespace graphviz
} // namespace utils
} // namespace lotus
