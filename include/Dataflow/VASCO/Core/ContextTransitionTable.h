#pragma once

#include "Dataflow/VASCO/Core/CallSite.h"

#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace vasco {

template <typename M, typename N, typename A> class ContextTransitionTable {
public:
  using ContextType = Context<M, N, A>;
  using ContextPtr = std::shared_ptr<ContextType>;
  using CallSiteType = CallSite<M, N, A>;

  void addTransition(const CallSiteType &CallSite, ContextPtr TargetContext) {
    if (TargetContext) {
      const auto &TargetMethod = TargetContext->getMethod();
      auto &TargetMap = Transitions[CallSite];
      auto [TargetIt, Inserted] =
          TargetMap.try_emplace(TargetMethod, TargetContext);
      if (!Inserted) {
        if (TargetIt->second == TargetContext) {
          return;
        }
        auto OldCallerIt = Callers.find(TargetIt->second);
        if (OldCallerIt != Callers.end()) {
          OldCallerIt->second.erase(CallSite);
        }
        TargetIt->second = TargetContext;
      }

      Callers[TargetContext].insert(CallSite);
      if (!DefaultCallSites.empty()) {
        DefaultCallSites.erase(CallSite);
      }

      if (auto Source = CallSite.getCallingContext()) {
        CallSitesOfContexts[Source].insert(CallSite);
      }
      return;
    }

    auto TransIt = Transitions.find(CallSite);
    if (TransIt != Transitions.end()) {
      for (const auto &Entry : TransIt->second) {
        auto CallerIt = Callers.find(Entry.second);
        if (CallerIt != Callers.end()) {
          CallerIt->second.erase(CallSite);
        }
      }
      Transitions.erase(TransIt);
    }

    const bool InsertedDefault = DefaultCallSites.insert(CallSite).second;
    if (InsertedDefault) {
      if (auto Source = CallSite.getCallingContext()) {
        CallSitesOfContexts[Source].insert(CallSite);
      }
    }
  }

  const std::map<ContextPtr, std::set<CallSiteType>> &getCallers() const {
    return Callers;
  }

  const std::set<CallSiteType> *getCallers(const ContextPtr &Target) const {
    auto It = Callers.find(Target);
    if (It == Callers.end()) {
      return nullptr;
    }
    return &It->second;
  }

  const std::map<ContextPtr, std::set<CallSiteType>> &
  getCallSitesOfContexts() const {
    return CallSitesOfContexts;
  }

  const std::set<CallSiteType> &getDefaultCallSites() const {
    return DefaultCallSites;
  }

  const std::map<M, ContextPtr> *getTargets(const CallSiteType &CallSite) const {
    auto It = Transitions.find(CallSite);
    if (It == Transitions.end()) {
      return nullptr;
    }
    return &It->second;
  }

  const std::map<CallSiteType, std::map<M, ContextPtr>> &getTransitions() const {
    return Transitions;
  }

  std::set<ContextPtr> reachableSet(ContextPtr Source, bool IgnoreFreed) const {
    std::set<ContextPtr> ReachableContexts;
    if (!Source) {
      return ReachableContexts;
    }

    std::vector<ContextPtr> Stack;
    Stack.push_back(std::move(Source));
    const bool HasDefaults = !DefaultCallSites.empty();

    while (!Stack.empty()) {
      auto Current = std::move(Stack.back());
      Stack.pop_back();

      auto SitesIt = CallSitesOfContexts.find(Current);
      if (SitesIt == CallSitesOfContexts.end()) {
        continue;
      }

      for (const auto &Site : SitesIt->second) {
        if (HasDefaults && DefaultCallSites.count(Site) != 0) {
          continue;
        }

        auto TargetsIt = Transitions.find(Site);
        if (TargetsIt == Transitions.end()) {
          continue;
        }

        for (const auto &TargetEntry : TargetsIt->second) {
          const auto &Target = TargetEntry.second;
          if (!Target) {
            continue;
          }
          if (IgnoreFreed && Target->isFreed()) {
            continue;
          }
          if (ReachableContexts.insert(Target).second) {
            Stack.push_back(Target);
          }
        }
      }
    }

    return ReachableContexts;
  }

private:
  std::map<ContextPtr, std::set<CallSiteType>> Callers;
  std::map<CallSiteType, std::map<M, ContextPtr>> Transitions;
  std::map<ContextPtr, std::set<CallSiteType>> CallSitesOfContexts;
  std::set<CallSiteType> DefaultCallSites;
};

} // namespace vasco
