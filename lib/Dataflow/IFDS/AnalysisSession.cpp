#include "Dataflow/IFDS/Core/AnalysisSession.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Analysis/CFG/ExternCallbackModel.h"
#include "Analysis/CFG/GlobalCtorsDtorsModel.h"
#include "Analysis/CallGraph/CallGraphBuilder.h"
#include "Analysis/CallGraph/Resolvers/OTFResolver.h"
#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"
#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/CFG.h>

#include <stdexcept>
#include <unordered_set>

namespace ifds {
namespace detail {
void AliasDeleter::operator()(lotus::AliasAnalysisWrapper *aa) const noexcept {
  delete aa;
}

OwnedAliasAnalysis make_alias_analysis(const llvm::Module &module,
                                       const lotus::AAConfig &config) {
  return OwnedAliasAnalysis(new lotus::AliasAnalysisWrapper(
      const_cast<llvm::Module &>(module), config));
}

bool alias_initialized(const lotus::AliasAnalysisWrapper *aa) {
  return aa && aa->isInitialized();
}

bool may_alias(lotus::AliasAnalysisWrapper &aa, const llvm::Value *a,
               const llvm::Value *b) {
  return aa.mayAlias(a, b);
}
} // namespace detail

namespace {
AnalysisSession::Options prepare(llvm::Module &module,
                                 AnalysisSession::Options options) {
  if (options.call_graph == lotus::CallGraphAnalysisType::Invalid)
    throw std::invalid_argument("Invalid call graph analysis");
  for (const auto &name : options.entry_points) {
    auto *function = module.getFunction(name);
    if (!function || function->isDeclaration() || function->empty())
      throw std::invalid_argument("Missing entry point: " + name);
  }
  if (options.model_external_callbacks)
    lotus::ExternCallbackModel::rewriteCalls(module);
  if (options.model_global_initializers) {
    auto *root =
        lotus::GlobalCtorsDtorsModel::buildModel(module, options.entry_points);
    if (root)
      options.entry_points = {root->getName().str()};
  }
  return options;
}
} // namespace
AnalysisGraph::AnalysisGraph(
    llvm::Module &module, std::shared_ptr<dataflow::controlflow::InterCFG> icfg,
    CalleeProvider provider,
    lotus::SparseLLVMControlFlow::AliasCheckFn may_alias)
    : m_module(module), m_icfg(std::move(icfg)),
      m_sparse(nullptr, std::move(may_alias)),
      m_has_injected_icfg(m_icfg != nullptr) {
  const bool injected_icfg = m_has_injected_icfg;
  if (!m_icfg)
    m_icfg = std::make_shared<dataflow::controlflow::LLVMInterCFG>(&module);
  if (m_icfg->getModule() != &module)
    throw std::invalid_argument("ICFG belongs to a different module");
  for (const auto &function : module) {
    if (function.isDeclaration())
      continue;
    for (const auto &block : function) {
      if (!injected_icfg) {
        if (const auto *term = block.getTerminator()) {
          auto &succs = m_successors[term];
          for (const auto *succ_bb : llvm::successors(&block)) {
            if (!succ_bb->empty())
              succs.push_back(&succ_bb->front());
          }
        }
      }
      for (const auto &inst : block) {
        auto *mutable_inst = const_cast<llvm::Instruction *>(&inst);
        if (injected_icfg) {
          Instructions succs;
          for (auto *succ : m_icfg->getSuccsOf(
                   mutable_inst,
                   dataflow::controlflow::FlowDirection::Forward)) {
            if (succ)
              succs.push_back(succ);
          }
          if (!succs.empty())
            m_successors.try_emplace(&inst, std::move(succs));
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (!call)
          continue;
        if (injected_icfg) {
          Instructions sites;
          for (auto *site : m_icfg->getReturnSitesOfCallAt(mutable_inst))
            if (site)
              sites.push_back(site);
          if (!sites.empty())
            m_return_sites.try_emplace(call, std::move(sites));
        } else if (inst.isTerminator()) {
          // IFDS/IDE distinguish normal and exceptional continuations.
          auto sit = m_successors.find(&inst);
          if (sit != m_successors.end() && !sit->second.empty())
            m_return_sites[call] = sit->second;
        }
        CalleeTargets targets;
        if (provider) {
          targets = provider(*call);
        } else {
          for (auto *callee : m_icfg->getCalleesOfCallAt(mutable_inst))
            targets.functions.push_back(callee);
          targets.complete = llvm::isa<llvm::Function>(
              call->getCalledOperand()->stripPointerCastsAndAliases());
        }
        auto &callees = m_callees[call];
        if (targets.functions.size() == 1) {
          const auto *callee = targets.functions.front();
          if (!callee) {
            targets.complete = false;
          } else {
            if (callee->getParent() != &module)
              throw std::invalid_argument(
                  "Callee belongs to a different module");
            callees.push_back(callee);
            m_callers[callee].push_back(call);
          }
        } else if (targets.functions.size() > 1) {
          llvm::SmallPtrSet<const llvm::Function *, 8> seen;
          callees.reserve(targets.functions.size());
          for (const auto *callee : targets.functions) {
            if (!callee) {
              targets.complete = false;
              continue;
            }
            if (callee->getParent() != &module)
              throw std::invalid_argument(
                  "Callee belongs to a different module");
            if (seen.insert(callee).second) {
              callees.push_back(callee);
              m_callers[callee].push_back(call);
            }
          }
        }
        if (!targets.complete || callees.empty())
          callees.push_back(nullptr);
      }
    }
  }
}

const AnalysisGraph::Instructions &
AnalysisGraph::successors(const llvm::Instruction *inst) const {
  static const Instructions empty;
  if (!m_has_injected_icfg && inst && !inst->isTerminator()) {
    auto cit = m_linear_cache.find(inst);
    if (cit != m_linear_cache.end())
      return cit->second;
    Instructions &vec = m_linear_cache[inst];
    if (const auto *next = inst->getNextNode())
      vec.push_back(next);
    return vec;
  }
  auto it = m_successors.find(inst);
  return it == m_successors.end() ? empty : it->second;
}
const AnalysisGraph::Instructions &
AnalysisGraph::return_sites(const llvm::CallBase *call) const {
  static const Instructions empty;
  if (!m_has_injected_icfg && call && !call->isTerminator()) {
    auto cit = m_linear_cache.find(call);
    if (cit != m_linear_cache.end())
      return cit->second;
    Instructions &vec = m_linear_cache[call];
    if (const auto *next = call->getNextNode())
      vec.push_back(next);
    return vec;
  }
  auto it = m_return_sites.find(call);
  return it == m_return_sites.end() ? empty : it->second;
}

AnalysisSession::AnalysisSession(llvm::Module &module)
    : AnalysisSession(module, Options{}) {}
AnalysisSession::AnalysisSession(llvm::Module &module, Options options,
                                 const TaintConfig *taint)
    : m_module(module), m_options(prepare(module, std::move(options))),
      m_taint(taint ? std::make_shared<const TaintConfig>(*taint) : nullptr) {}
AnalysisSession::~AnalysisSession() = default;

std::shared_ptr<lotus::AliasAnalysisWrapper> AnalysisSession::alias_analysis() {
  if (!m_alias)
    m_alias = std::make_shared<lotus::AliasAnalysisWrapper>(
        m_module, m_options.alias_config);
  return m_alias;
}
std::shared_ptr<const lotus::DIBasedTypeHierarchy>
AnalysisSession::type_hierarchy() {
  if (!m_hierarchy)
    m_hierarchy = std::make_shared<lotus::DIBasedTypeHierarchy>(m_module);
  return m_hierarchy;
}
std::shared_ptr<const AnalysisGraph> AnalysisSession::graph() {
  if (m_graph)
    return m_graph;
  // All bodies get graph data, including those used by custom seeds.
  std::vector<const llvm::Function *> roots;
  for (const auto &function : m_module)
    if (!function.isDeclaration())
      roots.push_back(&function);
  std::unique_ptr<lotus::Resolver> resolver;
  std::shared_ptr<lotus::AliasAnalysisWrapper> otf_aliases;
  if (m_options.call_graph == lotus::CallGraphAnalysisType::OTF) {
    type_hierarchy();
    m_vtables = std::make_shared<lotus::LLVMVFTableProvider>(m_module);
    otf_aliases = alias_analysis();
    auto alias_set_cache = std::make_shared<
        llvm::DenseMap<const llvm::Value *, std::vector<const llvm::Value *>>>();
    resolver = std::make_unique<lotus::OTFResolver>(
        &m_module, m_vtables.get(), m_hierarchy.get(),
        [otf_aliases, alias_set_cache](const llvm::Value *value,
                                       const llvm::Instruction *) {
          auto it = alias_set_cache->find(value);
          if (it != alias_set_cache->end())
            return it->second;
          std::vector<const llvm::Value *> result;
          otf_aliases->getAliasSet(value, result);
          alias_set_cache->try_emplace(value, result);
          return result;
        });
  } else {
    if (m_options.call_graph != lotus::CallGraphAnalysisType::NORESOLVE) {
      type_hierarchy();
      m_vtables = std::make_shared<lotus::LLVMVFTableProvider>(m_module);
    }
    resolver = lotus::Resolver::create(m_options.call_graph, &m_module,
                                       m_vtables.get(), m_hierarchy.get());
  }
  auto cg = std::make_shared<const lotus::CallGraph>(
      lotus::buildCallGraph(m_module, *resolver, roots));
  const bool use_alias_targets =
      m_options.call_graph == lotus::CallGraphAnalysisType::OTF;
  m_graph = std::make_shared<AnalysisGraph>(
      m_module, nullptr,
      [cg, otf_aliases, use_alias_targets](const llvm::CallBase &call) {
        auto found = cg->getCalleesOfCallAt(&call);
        std::vector<const llvm::Function *> functions(found.begin(),
                                                      found.end());
        if (use_alias_targets && otf_aliases && !call.getCalledFunction()) {
          std::vector<const llvm::Function *> alias_targets;
          otf_aliases->getIndirectCallTargets(const_cast<llvm::CallBase *>(&call),
                                              alias_targets);
          functions.insert(functions.end(), alias_targets.begin(),
                           alias_targets.end());
        }
        return CalleeTargets{
            std::move(functions),
            llvm::isa<llvm::Function>(
                call.getCalledOperand()->stripPointerCastsAndAliases())};
      },
      [this](const llvm::Value *left, const llvm::Value *right) {
        return this->alias_analysis()->mayAlias(left, right);
      });
  return m_graph;
}
std::shared_ptr<const FunctionIndex> AnalysisSession::function_index() {
  if (!m_functions)
    m_functions = std::make_shared<FunctionIndex>(m_module);
  return m_functions;
}
std::shared_ptr<const CallGraphSCCs> AnalysisSession::call_graph_sccs() {
  if (!m_sccs)
    m_sccs = std::make_shared<CallGraphSCCs>(function_index(), graph());
  return m_sccs;
}
std::shared_ptr<const UsedGlobals> AnalysisSession::used_globals() {
  if (!m_globals)
    m_globals = std::make_shared<UsedGlobals>(call_graph_sccs());
  return m_globals;
}
std::shared_ptr<const lotus::graph::IntervalReachabilityIndex>
AnalysisSession::call_graph_reachability() {
  if (!m_reachability)
    m_reachability = std::make_shared<lotus::graph::IntervalReachabilityIndex>(
        call_graph_sccs()->components());
  return m_reachability;
}
void AnalysisSession::invalidate() {
  m_reachability.reset();
  m_globals.reset();
  m_sccs.reset();
  m_functions.reset();
  m_graph.reset();
  m_vtables.reset();
  m_hierarchy.reset();
  m_alias.reset();
}
} // namespace ifds
