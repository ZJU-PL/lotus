//===-- NissePropagation.cpp
//--------------------------------------------------===//
// Copyright (C) 2023 Leon Frenot
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the implementation of the NissePropagation
///
//===----------------------------------------------------------------------===//

#include "llvm/Support/CommandLine.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std;
using namespace llvm;

/// \brief Shorthand for long long int
using ll = long long int;
/// \brief Shorthand for vector of long long int.
using vi = vector<ll>;
/// \brief Shorthand for vector of pairs of long long int.
using vpi = vector<pair<ll, ll>>;
using vs = vector<string>;

struct DenseGraph {
  vs vertexNames;
  unordered_map<string, int> nameToId;
  vector<pair<int, int>> edges;
  vector<uint8_t> inST;
  vector<vector<int>> inEdges;
  vector<vector<int>> outEdges;
};

static void initGraph(const string &input, DenseGraph &g, bool debug) {
  int count = 0;
  ifstream graph(input + ".graph");
  graph >> count;

  if (debug)
    cout << count << '\n';

  g.vertexNames.reserve(count);
  g.nameToId.reserve(count * 2);
  g.inEdges.resize(count);
  g.outEdges.resize(count);

  for (int i = 0; i < count; i++) {
    string tmp;
    graph >> tmp;
    g.nameToId.emplace(tmp, i);
    g.vertexNames.push_back(std::move(tmp));
  }

  if (debug) {
    for (const auto &v : g.vertexNames) {
      cout << v << ' ';
    }
    cout << '\n';
  }

  graph >> count;
  g.edges.resize(count);
  g.inST.assign(count, 0);
  for (int i = 0; i < count; i++) {
    int j = 0;
    string a, b;
    graph >> j >> a >> b;
    int u = g.nameToId[a];
    int v = g.nameToId[b];
    g.edges[j] = {u, v};
    g.outEdges[u].push_back(j);
    g.inEdges[v].push_back(j);
  }

  if (debug) {
    for (const auto &p : g.edges) {
      cout << g.vertexNames[p.first] << ' ' << g.vertexNames[p.second] << '\n';
    }
    cout << '\n';
  }

  graph >> count;
  for (int i = 0; i < count; i++) {
    int tmp = 0;
    graph >> tmp;
    if (tmp >= 0 && tmp < static_cast<int>(g.inST.size()))
      g.inST[tmp] = 1;
    if (debug)
      cout << tmp << ' ';
  }
  if (debug)
    cout << '\n';

  graph >> count;
  for (int i = 0; i < count; i++) {
    int tmp = 0;
    graph >> tmp;
    if (debug)
      cout << tmp << ' ';
  }
  if (debug)
    cout << '\n';
}

static vi initWeights(const vpi &prof, size_t edgeCount, bool debug) {
  vi weights(edgeCount, 0);
  for (const auto &pair : prof) {
    weights[pair.first] = pair.second;
  }

  if (debug) {
    for (ll w : weights) {
      cout << w << ' ';
    }
    cout << '\n';
  }

  return weights;
}

static void propagation(const DenseGraph &g, vi &weights, int rootId) {
  // Iterative post-order spanning-tree propagation: O(V + E) time and safe
  // against stack overflow on deep CFGs.
  struct Frame {
    int v;
    int parentEdge;
    bool expanded;
  };
  vector<Frame> stack;
  stack.reserve(g.vertexNames.size());
  stack.push_back({rootId, -1, false});

  while (!stack.empty()) {
    Frame f = stack.back();
    stack.pop_back();
    if (!f.expanded) {
      stack.push_back({f.v, f.parentEdge, true});
      for (int ep : g.inEdges[f.v]) {
        if (ep != f.parentEdge && g.inST[ep]) {
          stack.push_back({g.edges[ep].first, ep, false});
        }
      }
      for (int ep : g.outEdges[f.v]) {
        if (ep != f.parentEdge && g.inST[ep]) {
          stack.push_back({g.edges[ep].second, ep, false});
        }
      }
    } else if (f.parentEdge != -1) {
      ll in_sum = 0;
      for (int ep : g.inEdges[f.v])
        in_sum += weights[ep];
      ll out_sum = 0;
      for (int ep : g.outEdges[f.v])
        out_sum += weights[ep];
      weights[f.parentEdge] =
          (in_sum > out_sum) ? (in_sum - out_sum) : (out_sum - in_sum);
    }
  }
}

static void outputCout(const DenseGraph &g, const vi &weights) {
  const size_t size = g.edges.size();
  for (size_t i = 0; i < size; i++) {
    cout << g.vertexNames[g.edges[i].first] << " -> "
         << g.vertexNames[g.edges[i].second] << " : " << weights[i] << '\n';
  }
  cout << '\n';
}

static void outputFile(const string &filename, const DenseGraph &g,
                       const vi &weights) {
  ofstream file(filename + ".edges", ios::out | ios::app);

  if (file.bad()) {
    cout << "Could not open file " << filename << ".edges\n";
    outputCout(g, weights);
  }

  const size_t size = g.edges.size();
  for (size_t i = 0; i < size; i++) {
    file << g.vertexNames[g.edges[i].first] << " -> "
         << g.vertexNames[g.edges[i].second] << " : " << weights[i] << '\n';
  }

  file << '\n';
  file.close();

  ofstream bbFile(filename + ".bb", ios::out | ios::app);

  if (bbFile.bad()) {
    cout << "Could not open file " << filename << ".bb\n";
    outputCout(g, weights);
  }

  vi bbFrequency(g.vertexNames.size(), 0);
  vector<uint8_t> hasFreq(g.vertexNames.size(), 0);
  for (size_t i = 0; i < size; i++) {
    const int dst = g.edges[i].second;
    bbFrequency[dst] += weights[i];
    hasFreq[dst] = 1;
  }

  vector<int> order;
  order.reserve(g.vertexNames.size());
  for (size_t i = 0; i < g.vertexNames.size(); ++i) {
    if (hasFreq[i])
      order.push_back(static_cast<int>(i));
  }
  sort(order.begin(), order.end(), [&](int a, int b) {
    return g.vertexNames[a] < g.vertexNames[b];
  });

  for (int id : order) {
    bbFile << g.vertexNames[id] << " : " << bbFrequency[id] << '\n';
  }

  bbFile << '\n';
  bbFile.close();
}

int main(int argc, char **argv) {
  cl::opt<string> InfoFilename(cl::Positional, cl::desc("<info file>"),
                               cl::Required);
  cl::opt<string> ProfFilename(cl::Positional, cl::desc("<prof file>"),
                               cl::Required);
  cl::opt<string> OutputExtension("o", cl::desc("Specify output extension"),
                                  cl::value_desc("extension"));
  cl::opt<bool> Debug("d", cl::desc("Enable debug messages"));
  cl::opt<bool> Separate(
      "s", cl::desc("Do separate profilings for each function execution"));

  cl::ParseCommandLineOptions(argc, argv);
  vector<pair<string, int>> functions;
  vector<vpi> functionProfiles;

  {
    ifstream info_file(InfoFilename);
    string function_name;
    int sz = 0;
    while (info_file >> function_name >> sz) {
      functions.emplace_back(std::move(function_name), sz);
    }
  }

  functionProfiles.resize(functions.size());
  {
    ifstream prof_file(ProfFilename);
    for (size_t idx = 0; idx < functions.size(); ++idx) {
      int sz = functions[idx].second;
      auto &prof = functionProfiles[idx];
      prof.reserve(sz > 0 ? static_cast<size_t>(sz) : 0);
      while (sz-- > 0) {
        ll edgeIdx = 0, count = 0;
        prof_file >> edgeIdx >> count;
        prof.emplace_back(edgeIdx, count);
      }
    }
  }

  for (size_t idx = 0; idx < functions.size(); ++idx) {
    const string &function_name = functions[idx].first;
    const vpi &prof = functionProfiles[idx];

    DenseGraph g;
    if (Debug) {
      cout << "\nComputing the graph of " << function_name << "\n\n";
    }

    initGraph(function_name, g, Debug);

    if (Debug) {
      cout << "\nComputing the input weights\n\n";
    }

    vi w = initWeights(prof, g.edges.size(), Debug);

    if (Debug) {
      cout << "\nPropagating the weights\n\n";
    }

    auto rootIt = g.nameToId.find("0");
    if (rootIt != g.nameToId.end()) {
      propagation(g, w, rootIt->second);
    }

    if (!OutputExtension.empty()) {
      cout << "Writing '" << function_name << OutputExtension << "'... and\n";
      outputFile(function_name + OutputExtension, g, w);
    } else {
      cout << "Printing the weights of '" << function_name << "'...\n";
      outputCout(g, w);
    }
  }

  return 0;
}