#pragma once

#include "Utils/ADT/TarjanScc.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace lotus {
namespace graph {
using Vertex = uint32_t;
using Adjacency = std::vector<std::vector<Vertex>>;

class IntervalReachabilityIndex;

/// Immutable SCC condensation of a dense-ID directed graph. Component IDs are
/// sinks first: every inter-component edge goes to a smaller ID. Includes
/// isolated vertices; construction uses Lotus's iterative Tarjan
/// implementation.
class SCCGraph {
  friend class IntervalReachabilityIndex;

public:
  explicit SCCGraph(const Adjacency &graph) {
    if (graph.size() > std::numeric_limits<Vertex>::max() - 2)
      throw std::length_error("Too many graph vertices");
    const size_t numVerts = graph.size();
    for (const auto &row : graph)
      for (auto target : row)
        if (target >= numVerts)
          throw std::out_of_range("Invalid graph edge");
    auto successors = [&graph](Vertex node) -> const std::vector<Vertex> & {
      return graph[node];
    };
    std::vector<Vertex> order;
    const auto count = FindStronglyConnectedComponents<Vertex>(
        static_cast<Vertex>(numVerts), successors, m_component, order);
    m_members.resize(count);
    m_successors.resize(count);
    m_predecessors.resize(count);
    m_cyclic.assign(count, 0);

    // Pre-size m_members[c] exactly before filling in ascending vertex order.
    std::vector<Vertex> memberCounts(count, 0);
    for (Vertex v = 0; v < numVerts; ++v)
      ++memberCounts[m_component[v]];
    for (Vertex c = 0; c < count; ++c) {
      m_members[c].reserve(memberCounts[c]);
      if (memberCounts[c] > 1)
        m_cyclic[c] = 1;
    }
    for (Vertex v = 0; v < numVerts; ++v)
      m_members[m_component[v]].push_back(v);

    // Deduplicate inter-SCC edges per component with a stamp array in O(V + E)
    // without pushing parallel edges or allocating temporary sets.
    constexpr Vertex kNotSeen = std::numeric_limits<Vertex>::max();
    std::vector<Vertex> lastSeen(count, kNotSeen);
    std::vector<Vertex> predCounts(count, 0);
    for (Vertex c = 0; c < count; ++c) {
      auto &succRow = m_successors[c];
      for (Vertex v : m_members[c]) {
        for (Vertex target : graph[v]) {
          const Vertex next = m_component[target];
          if (next != c) {
            if (lastSeen[next] != c) {
              lastSeen[next] = c;
              succRow.push_back(next);
              ++predCounts[next];
            }
          } else if (target == v) {
            m_cyclic[c] = 1;
          }
        }
      }
      if (succRow.size() > 1)
        std::sort(succRow.begin(), succRow.end());
    }

    for (Vertex c = 0; c < count; ++c)
      m_predecessors[c].reserve(predCounts[c]);
    for (Vertex c = 0; c < count; ++c)
      for (Vertex next : m_successors[c])
        m_predecessors[next].push_back(c);
  }
  size_t numVertices() const { return m_component.size(); }
  size_t size() const { return m_members.size(); }
  Vertex componentOf(Vertex vertex) const { return m_component.at(vertex); }
  const std::vector<Vertex> &members(Vertex component) const {
    return m_members.at(component);
  }
  const std::vector<Vertex> &successors(Vertex component) const {
    return m_successors.at(component);
  }
  const std::vector<Vertex> &predecessors(Vertex component) const {
    return m_predecessors.at(component);
  }
  bool cyclic(Vertex component) const { return m_cyclic.at(component) != 0; }

private:
  Vertex componentOfUnchecked(Vertex vertex) const noexcept {
    return m_component[vertex];
  }
  const std::vector<Vertex> &membersUnchecked(Vertex component) const noexcept {
    return m_members[component];
  }
  const std::vector<Vertex> &
  successorsUnchecked(Vertex component) const noexcept {
    return m_successors[component];
  }
  const std::vector<Vertex> &
  predecessorsUnchecked(Vertex component) const noexcept {
    return m_predecessors[component];
  }

  std::vector<Vertex> m_component;
  Adjacency m_members, m_successors, m_predecessors;
  std::vector<uint8_t> m_cyclic;
};
} // namespace graph
} // namespace lotus
