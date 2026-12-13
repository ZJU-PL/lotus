#include "IR/UseTraceSSA/TemporalHistory.h"

#include <cstdint>
#include <stdexcept>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>

namespace lotus {
namespace usetracessa {
FlowNodeID TemporalHistory::before(const TraceFlowGraph &g, SiteID site) const {
  return g.before(id, sites.at(site), execution);
}
FlowNodeID TemporalHistory::after(const TraceFlowGraph &g, SiteID site) const {
  return g.after(id, sites.at(site), execution);
}
FlowNodeID TemporalHistory::entry(const TraceFlowGraph &g) const {
  return g.definition(id, execution);
}
TemporalHistory TemporalHistory::append(TraceFlowGraph &g, FunctionID id,
                                        std::string name, const Program &cfg,
                                        const std::vector<TemporalEffect> &effects,
                                        bool annotateExits) {
  TemporalHistory result;
  result.id = id;
  for (const auto &effect : effects)
    if (effect.site >= cfg.operations().size())
      throw std::invalid_argument("UseTraceSSA: temporal effect outside CFG");
  Program p;
  for (const auto &b : cfg.blocks()) p.addBlock(b.name);
  if (cfg.blocks().empty()) {
    g.addHistory(id, std::move(name), Graph::build(std::move(p)));
    return result;
  }
  p.setEntry(cfg.entry());
  for (const auto &e : cfg.edges()) p.addEdge(e.from, e.to, e.label);
  result.execution = p.addValue("execution");
  p.addOperation(p.entry(), "temporal entry", {}, {result.execution});
  auto add = [&](SiteID old, BlockID block, EdgeID edge) {
    const auto &label = cfg.operations()[old].label;
    result.sites[old] = edge == InvalidID ?
        p.addOperation(block, label, {result.execution}) :
        p.addEdgeOperation(edge, label, {result.execution});
  };
  llvm::SmallVector<std::uint8_t, 32> successors(cfg.blocks().size(), 0);
  for (const auto &e : cfg.edges()) successors[e.from] = 1;
  for (BlockID b = 0; b < cfg.blocks().size(); ++b) {
    for (auto site : cfg.blocks()[b].operations) add(site, b, InvalidID);
    if (!successors[b])
      result.exits[b] = p.addOperation(b, "temporal exit", {result.execution});
  }
  for (EdgeID e = 0; e < cfg.edges().size(); ++e)
    for (auto site : cfg.edges()[e].operations) add(site, InvalidID, e);
  g.addHistory(id, std::move(name), Graph::build(std::move(p)));
  const HistoryLayer &layer = g.layer(id);
  for (const auto &effect : effects) {
    const UseVersion *u = layer.history.use(result.sites.at(effect.site),
                                            result.execution);
    if (!u) continue;
    FlowNodeID n = layer.versions[u->after];
    if (effect.events != Event::None)
      g.annotate(n, effect.events, effect.objects, effect.certainty);
    if (effect.native != NoNativeID) g.setNative(n, effect.native);
  }
  if (annotateExits) {
    for (const auto &exit : result.exits) {
      if (const UseVersion *u = layer.history.use(exit.second, result.execution))
        g.annotate(layer.versions[u->after], Event::Exit);
    }
  }
  return result;
}
namespace {
void connectTargets(TraceFlowGraph &g, const TemporalHistory &caller,
                    SiteID site, CallSiteID callSite,
                    llvm::ArrayRef<const TemporalHistory *> targets,
                    bool completeTargets, ObjectSet objects) {
  if (callSite == NoNativeID || (targets.empty() && completeTargets))
    throw std::invalid_argument("UseTraceSSA: invalid temporal call");
  const HistoryLayer &callerLayer = g.layer(caller.id);
  const UseVersion *callerUse =
      callerLayer.history.use(caller.sites.at(site), caller.execution);
  if (!callerUse)
    throw std::invalid_argument("UseTraceSSA: missing caller site port");
  FlowNodeID before = callerLayer.versions[callerUse->before];
  FlowNodeID after = callerLayer.versions[callerUse->after];
  if (g.node(after).events != Event::None || !g.node(after).effects.empty())
    throw std::invalid_argument("UseTraceSSA: call splice requires a separate effect site");
  llvm::SmallVector<FlowEdge, 8> pending;
  for (const auto *targetPtr : targets) {
    const auto &target = *targetPtr;
    const HistoryLayer &targetLayer = g.layer(target.id);
    VersionID entryVer = targetLayer.history.definition(target.execution);
    if (entryVer == InvalidID)
      throw std::invalid_argument("UseTraceSSA: unreachable definition port");
    FlowEdge call;
    call.from = before;
    call.to = targetLayer.versions[entryVer];
    call.kind = FlowKind::Call;
    call.callSite = callSite;
    call.objects = objects;
    pending.push_back(std::move(call));
    for (const auto &exit : target.exits) {
      const UseVersion *exitUse =
          targetLayer.history.use(exit.second, target.execution);
      if (!exitUse) continue;
      FlowEdge ret;
      ret.from = targetLayer.versions[exitUse->after];
      ret.to = after;
      ret.kind = FlowKind::Return;
      ret.callSite = callSite;
      ret.objects = objects;
      pending.push_back(std::move(ret));
    }
  }
  if (completeTargets)
    for (auto eid : g.outgoing(before)) {
      const auto &e = g.edge(eid);
      if (e.enabled && e.to == after && e.kind == FlowKind::History) g.disableEdge(eid);
    }
  for (auto &e : pending) g.addEdge(std::move(e));
  if (!completeTargets) g.addIssue("unresolved temporal call target or external effect");
}
} // namespace
void TemporalHistory::connectCall(TraceFlowGraph &g,
                                  const TemporalHistory &caller, SiteID site,
                                  CallSiteID callSite,
                                  const std::vector<TemporalHistory> &targets,
                                  bool completeTargets, ObjectSet objects) {
  llvm::SmallVector<const TemporalHistory *, 4> references;
  references.reserve(targets.size());
  for (const auto &target : targets)
    references.push_back(&target);
  connectTargets(g, caller, site, callSite, references, completeTargets,
                 std::move(objects));
}
void TemporalHistory::connectDirectCall(TraceFlowGraph &g,
                                        const TemporalHistory &caller,
                                        SiteID site, CallSiteID callSite,
                                        const TemporalHistory &target,
                                        bool completeTargets,
                                        ObjectSet objects) {
  const TemporalHistory *reference = &target;
  connectTargets(g, caller, site, callSite, {reference}, completeTargets,
                 std::move(objects));
}
} // namespace usetracessa
} // namespace lotus
