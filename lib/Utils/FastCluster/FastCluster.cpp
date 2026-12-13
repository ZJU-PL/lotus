//
// C++ standalone version of fastcluster by Daniel Müllner
//
// Copyright: Christoph Dalitz, 2020
//            Daniel Müllner, 2011
// License:   BSD style license
//            (see the file LICENSE for details)
//


#include <assert.h>
#include <cstdint>
#include <cstring>
#include <vector>
#include <algorithm>

#include "Utils/FastCluster/FastCluster.h"

// Code by Daniel Müllner
// workaround to make it usable as a standalone version (without R)
inline bool fc_isnan(double)
{
    return false;
}
#include "FastClusterLinkage.inc"
#include "FastClusterDendrogram.inc"

//
// Assigns cluster labels (0, ..., nclust-1) to the n points such
// that the cluster result is split into nclust clusters.
//
// Input arguments:
//   n      = number of observables
//   merge  = clustering result in R format
//   nclust = number of clusters
// Output arguments:
//   labels = allocated integer array of size n for result
//
void cutree_k(int n, const int* merge, int nclust, int* labels)
{
    if (nclust > n || nclust < 2)
    {
        for (int j = 0; j < n; ++j) labels[j] = 0;
        return;
    }

    // Build parent links over the first m = n - nclust merges in O(n) time,
    // then propagate each merge step's final root in a single reverse pass.
    // This produces the exact same last_merge[j] as the O(n^2) scan.
    const int m = n - nclust;
    std::vector<int> leaf_parent(n, 0);
    std::vector<int> merge_parent(m + 1, 0);
    for (int k = 1; k <= m; ++k)
    {
        const int m1 = merge[k - 1];
        const int m2 = merge[n - 1 + k - 1];
        if (m1 < 0)
            leaf_parent[-m1 - 1] = k;
        else
            merge_parent[m1] = k;
        if (m2 < 0)
            leaf_parent[-m2 - 1] = k;
        else
            merge_parent[m2] = k;
    }

    std::vector<int> root_merge(m + 1, 0);
    for (int k = m; k >= 1; --k)
    {
        const int p = merge_parent[k];
        root_merge[k] = p ? root_merge[p] : k;
    }

    // Assign sequential cluster labels in ascending leaf order.
    int label = 0;
    std::vector<int> z(m + 1, -1);
    for (int j = 0; j < n; ++j)
    {
        const int lp = leaf_parent[j];
        if (lp == 0)   // still singleton
        {
            labels[j] = label++;
        }
        else
        {
            const int rm = root_merge[lp];
            if (z[rm] < 0)
            {
                z[rm] = label++;
            }
            labels[j] = z[rm];
        }
    }
}

//
// Assigns cluster labels (0, ..., nclust-1) to the n points such
// that the hierarchical clustering is stopped when cluster distance >= cdist
//
// Input arguments:
//   n      = number of observables
//   merge  = clustering result in R format
//   height = cluster distance at each merge step
//   cdist  = cutoff cluster distance
// Output arguments:
//   labels = allocated integer array of size n for result
//
void cutree_cdist(int n, const int* merge, double* height, double cdist, int* labels)
{

    int k;

    for (k=0; k<(n-1); k++)
    {
        if (height[k] >= cdist)
        {
            break;
        }
    }
    cutree_k(n, merge, n-k, labels);
}


//
// Hierarchical clustering with one of Daniel Muellner's fast algorithms
//
// Input arguments:
//   n       = number of observables
//   distmat = condensed distance matrix, i.e. an n*(n-1)/2 array representing
//             the upper triangle (without diagonal elements) of the distance
//             matrix, e.g. for n=4:
//               d00 d01 d02 d03
//               d10 d11 d12 d13   ->  d01 d02 d03 d12 d13 d23
//               d20 d21 d22 d23
//               d30 d31 d32 d33
//   method  = cluster metric (see enum hclust_fast_methods)
// Output arguments:
//   merge   = allocated (n-1)x2 matrix (2*(n-1) array) for storing result.
//             Result follows R hclust convention:
//              - observable indices start with one
//              - merge[i][] contains the merged nodes in step i
//              - merge[i][j] is negative when the node is an atom
//   height  = allocated (n-1) array with distances at each merge step
// Return code:
//   0 = ok
//   1 = invalid method
//
int hclust_fast(int n, double* distmat, int method, int* merge, double* height)
{

    // call appropriate clustering function
    cluster_result Z2(n-1);
    if (method == HCLUST_METHOD_SINGLE)
    {
        // single link
        MST_linkage_core(n, distmat, Z2);
    }
    else if (method == HCLUST_METHOD_COMPLETE)
    {
        // complete link
        NN_chain_core<METHOD_METR_COMPLETE, t_float>(n, distmat, NULL, Z2);
    }
    else if (method == HCLUST_METHOD_AVERAGE)
    {
        // best average distance
        std::vector<int32_t> members(n, 1);
        NN_chain_core<METHOD_METR_AVERAGE, int32_t>(n, distmat, members.data(), Z2);
    }
    else if (method == HCLUST_METHOD_MEDIAN)
    {
        // best median distance (beware: O(n^3))
        generic_linkage<METHOD_METR_MEDIAN, t_float>(n, distmat, NULL, Z2);
    }
    else
    {
        return 1;
    }

    if (method == HCLUST_METHOD_MEDIAN)
    {
        generate_R_dendrogram<true>(merge, height, NULL, Z2, n);
    }
    else
    {
        generate_R_dendrogram<false>(merge, height, NULL, Z2, n);
    }

    return 0;
}
