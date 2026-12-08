#ifndef SBV_WARP_SBV_CUH
#define SBV_WARP_SBV_CUH

#include <algorithm>
#include <cstdint>
#include <vector>

#include "CudaUtils.cuh"

namespace sbv {

// ============================================================================
// Core Constants & SoA Chunk Layout (1024-bit Warp-Cooperative Sparse BitVec)
// ============================================================================
// Each chunk represents 1024 contiguous element IDs:
//   [base * 1024, (base + 1) * 1024)
// stored as 32 x 32-bit words (128 bytes). Separating ChunkBits (128B aligned)
// from ChunkMeta (base, next) ensures that when all 32 lanes of a warp access
// `poolBits[idx].words[lane]`, the hardware issues a single coalesced 128-byte
// cache-line transaction.
//
// Canonical invariant maintained by all operations:
//   1. Chunks in a bit-vector are strictly sorted by ascending `base`.
//   2. No chunk in a bit-vector has all-zero words (empty set == NULL_CHUNK).
// ============================================================================

static constexpr uint32_t WARP_SIZE = 32u;
static constexpr uint32_t WORDS_PER_CHUNK = 32u;
static constexpr uint32_t BITS_PER_WORD = 32u;
static constexpr uint32_t BITS_PER_CHUNK = WORDS_PER_CHUNK * BITS_PER_WORD;  // 1024

static constexpr uint32_t WORD_SHIFT = 5u;   // log2(32)
static constexpr uint32_t CHUNK_SHIFT = 10u; // log2(1024)
static constexpr uint32_t WORD_MASK = WORDS_PER_CHUNK - 1u;  // 31
static constexpr uint32_t BIT_MASK = BITS_PER_WORD - 1u;     // 31
static constexpr uint32_t NULL_CHUNK = 0xFFFFFFFFu;
static constexpr uint32_t FULL_WARP_MASK = 0xFFFFFFFFu;

struct alignas(128) ChunkBits {
  uint32_t words[WORDS_PER_CHUNK];
};

struct ChunkMeta {
  uint32_t base;  // chunk index = element_id >> CHUNK_SHIFT
  uint32_t next;  // next chunk index in pool, or NULL_CHUNK
};

// Lightweight POD view passed by value into CUDA kernels.
// If `freeListHead` is non-null, allocations recycle freed chunks via an
// ABA-safe 64-bit tagged lock-free stack before bumping `poolPtr`.
struct WarpSBVPoolView {
  ChunkBits* poolBits = nullptr;
  ChunkMeta* poolMeta = nullptr;
  uint32_t* poolPtr = nullptr;
  uint32_t poolCap = 0;
  int* oomFlag = nullptr;
  uint64_t* freeListHead = nullptr;  // optional; upper 32b = tag, lower 32b = idx
};

// ============================================================================
// Context-Sensitive ID Packing Helpers (Host & Device)
// ============================================================================
// Useful for context-sensitive pointer analysis (k-CFA / k-obj / type-sens)
// where elements are (contextId, varOrObjId) pairs. Grouping by contextId in
// the upper bits keeps objects from the same context spatially local inside
// the same 1024-bit chunks, maximizing chunk density and cache locality.

#ifdef __CUDACC__
#define SBV_HD __host__ __device__ __forceinline__
#else
#define SBV_HD inline
#endif

SBV_HD uint32_t packCtxId(uint32_t ctxId, uint32_t localId,
                          uint32_t localBits) {
  return (ctxId << localBits) | localId;
}

SBV_HD uint32_t unpackCtx(uint32_t packed, uint32_t localBits) {
  return packed >> localBits;
}

SBV_HD uint32_t unpackLocalId(uint32_t packed, uint32_t localBits) {
  return packed & ((1u << localBits) - 1u);
}

#undef SBV_HD

// ============================================================================
// Device Primitives
// ============================================================================
#ifdef __CUDACC__

namespace detail {

__device__ __forceinline__ uint32_t popFreeChunkLane0(
    const WarpSBVPoolView& pool) {
  if (pool.freeListHead == nullptr) return NULL_CHUNK;
  auto* headAddr = reinterpret_cast<unsigned long long*>(pool.freeListHead);
  unsigned long long oldTagged = *headAddr;
  while (static_cast<uint32_t>(oldTagged) != NULL_CHUNK) {
    uint32_t idx = static_cast<uint32_t>(oldTagged);
    uint32_t tag = static_cast<uint32_t>(oldTagged >> 32);
    uint32_t nextIdx = pool.poolMeta[idx].next;
    unsigned long long newTagged =
        (static_cast<unsigned long long>(tag + 1u) << 32) |
        static_cast<unsigned long long>(nextIdx);
    unsigned long long prev = atomicCAS(headAddr, oldTagged, newTagged);
    if (prev == oldTagged) {
      return idx;
    }
    oldTagged = prev;
  }
  return NULL_CHUNK;
}

__device__ __forceinline__ void pushFreeChainLane0(
    uint32_t headIdx, uint32_t tailIdx, const WarpSBVPoolView& pool) {
  if (pool.freeListHead == nullptr || headIdx == NULL_CHUNK) return;
  auto* headAddr = reinterpret_cast<unsigned long long*>(pool.freeListHead);
  unsigned long long oldTagged = *headAddr;
  for (;;) {
    uint32_t oldHead = static_cast<uint32_t>(oldTagged);
    uint32_t tag = static_cast<uint32_t>(oldTagged >> 32);
    pool.poolMeta[tailIdx].next = oldHead;
    __threadfence();
    unsigned long long newTagged =
        (static_cast<unsigned long long>(tag + 1u) << 32) |
        static_cast<unsigned long long>(headIdx);
    unsigned long long prev = atomicCAS(headAddr, oldTagged, newTagged);
    if (prev == oldTagged) break;
    oldTagged = prev;
  }
}

}  // namespace detail

// ----------------------------------------------------------------------------
// 1. Allocation & Reclamation
// ----------------------------------------------------------------------------

// Allocates one chunk cooperatively across the warp (lane 0 pops from free-list
// or bumps `poolPtr`, then broadcasts the chunk index to all 32 lanes).
__device__ __forceinline__ uint32_t warpAllocChunk(
    uint32_t lane, uint32_t base, uint32_t next, const WarpSBVPoolView& pool) {
  uint32_t idx = NULL_CHUNK;
  if (lane == 0u) {
    uint32_t alloc = detail::popFreeChunkLane0(pool);
    if (alloc == NULL_CHUNK) {
      alloc = atomicAdd(pool.poolPtr, 1u);
      if (alloc >= pool.poolCap) {
        if (pool.oomFlag != nullptr) atomicExch(pool.oomFlag, 1);
        alloc = NULL_CHUNK;
      }
    }
    if (alloc != NULL_CHUNK) {
      pool.poolMeta[alloc].base = base;
      pool.poolMeta[alloc].next = next;
      idx = alloc;
    }
  }
  return __shfl_sync(FULL_WARP_MASK, idx, 0);
}

// Single-thread chunk allocation (used by ownerSetBit).
__device__ __forceinline__ uint32_t ownerAllocChunk(
    uint32_t base, uint32_t next, const WarpSBVPoolView& pool) {
  uint32_t alloc = detail::popFreeChunkLane0(pool);
  if (alloc == NULL_CHUNK) {
    alloc = atomicAdd(pool.poolPtr, 1u);
    if (alloc >= pool.poolCap) {
      if (pool.oomFlag != nullptr) atomicExch(pool.oomFlag, 1);
      return NULL_CHUNK;
    }
  }
  pool.poolMeta[alloc].base = base;
  pool.poolMeta[alloc].next = next;
  return alloc;
}

// Reclaims an entire chunk chain (e.g., old DeltaP[x] after merging) into the
// lock-free free-list in a single atomicCAS. Safe no-op if freeListHead is null.
__device__ __forceinline__ void ownerFreeList(uint32_t* headPtr,
                                              const WarpSBVPoolView& pool) {
  uint32_t head = *headPtr;
  *headPtr = NULL_CHUNK;
  if (head == NULL_CHUNK || pool.freeListHead == nullptr) return;
  uint32_t tail = head;
  while (pool.poolMeta[tail].next != NULL_CHUNK) {
    tail = pool.poolMeta[tail].next;
  }
  detail::pushFreeChainLane0(head, tail, pool);
}

__device__ __forceinline__ void warpFreeList(uint32_t lane, uint32_t* headPtr,
                                             const WarpSBVPoolView& pool) {
  if (lane == 0u) {
    ownerFreeList(headPtr, pool);
  }
  __syncwarp(FULL_WARP_MASK);
}

// ----------------------------------------------------------------------------
// 2. Single-Bit Operations (Owner-Writes & Read-Only Queries)
// ----------------------------------------------------------------------------

// Extracted from gpa.cu: Owner-only single-thread bit insertion.
// Returns true iff the bit transitioned 0 -> 1.
__device__ inline bool ownerSetBit(uint32_t* headPtr, uint32_t id,
                                   const WarpSBVPoolView& pool) {
  const uint32_t base = id >> CHUNK_SHIFT;
  const uint32_t wordIdx = (id >> WORD_SHIFT) & WORD_MASK;
  const uint32_t mask = 1u << (id & BIT_MASK);

  uint32_t prev = NULL_CHUNK;
  uint32_t curr = *headPtr;
  while (curr != NULL_CHUNK && pool.poolMeta[curr].base < base) {
    prev = curr;
    curr = pool.poolMeta[curr].next;
  }
  if (curr != NULL_CHUNK && pool.poolMeta[curr].base == base) {
    uint32_t old = pool.poolBits[curr].words[wordIdx];
    pool.poolBits[curr].words[wordIdx] = old | mask;
    return (old & mask) == 0u;
  }
  uint32_t nidx = ownerAllocChunk(base, curr, pool);
  if (nidx == NULL_CHUNK) return false;

#pragma unroll
  for (uint32_t w = 0; w < WORDS_PER_CHUNK; ++w) {
    pool.poolBits[nidx].words[w] = 0u;
  }
  pool.poolBits[nidx].words[wordIdx] = mask;
  if (prev == NULL_CHUNK) {
    *headPtr = nidx;
  } else {
    pool.poolMeta[prev].next = nidx;
  }
  return true;
}

// Warp-cooperative single-bit insertion (coalesced zero-init on new chunk).
// Returns true across all lanes iff the bit transitioned 0 -> 1.
__device__ inline bool warpSetBit(uint32_t lane, uint32_t* headPtr, uint32_t id,
                                  const WarpSBVPoolView& pool) {
  const uint32_t base = id >> CHUNK_SHIFT;
  const uint32_t wordIdx = (id >> WORD_SHIFT) & WORD_MASK;
  const uint32_t mask = 1u << (id & BIT_MASK);

  uint32_t prev = NULL_CHUNK;
  uint32_t curr = *headPtr;
  while (curr != NULL_CHUNK && pool.poolMeta[curr].base < base) {
    prev = curr;
    curr = pool.poolMeta[curr].next;
  }
  if (curr != NULL_CHUNK && pool.poolMeta[curr].base == base) {
    int inserted = 0;
    if (lane == wordIdx) {
      uint32_t old = pool.poolBits[curr].words[lane];
      pool.poolBits[curr].words[lane] = old | mask;
      inserted = ((old & mask) == 0u) ? 1 : 0;
    }
    return __shfl_sync(FULL_WARP_MASK, inserted, static_cast<int>(wordIdx)) != 0;
  }
  uint32_t nidx = warpAllocChunk(lane, base, curr, pool);
  if (nidx == NULL_CHUNK) return false;
  pool.poolBits[nidx].words[lane] = (lane == wordIdx) ? mask : 0u;
  if (lane == 0u) {
    if (prev == NULL_CHUNK) {
      *headPtr = nidx;
    } else {
      pool.poolMeta[prev].next = nidx;
    }
  }
  __syncwarp(FULL_WARP_MASK);
  return true;
}

// Single-thread membership test: returns true iff `id` is set.
__device__ inline bool ownerTestBit(uint32_t head, uint32_t id,
                                    const WarpSBVPoolView& pool) {
  const uint32_t base = id >> CHUNK_SHIFT;
  const uint32_t wordIdx = (id >> WORD_SHIFT) & WORD_MASK;
  const uint32_t mask = 1u << (id & BIT_MASK);

  uint32_t curr = head;
  while (curr != NULL_CHUNK && pool.poolMeta[curr].base < base) {
    curr = pool.poolMeta[curr].next;
  }
  if (curr != NULL_CHUNK && pool.poolMeta[curr].base == base) {
    return (pool.poolBits[curr].words[wordIdx] & mask) != 0u;
  }
  return false;
}

__device__ inline bool warpTestBit(uint32_t lane, uint32_t head, uint32_t id,
                                   const WarpSBVPoolView& pool) {
  int found = 0;
  if (lane == 0u) {
    found = ownerTestBit(head, id, pool) ? 1 : 0;
  }
  return __shfl_sync(FULL_WARP_MASK, found, 0) != 0;
}

// Warp-cooperative single-bit clear (prunes chunk if it becomes all-zero).
// Returns true across all lanes iff the bit transitioned 1 -> 0.
__device__ inline bool warpClearBit(uint32_t lane, uint32_t* headPtr,
                                    uint32_t id, const WarpSBVPoolView& pool) {
  const uint32_t base = id >> CHUNK_SHIFT;
  const uint32_t wordIdx = (id >> WORD_SHIFT) & WORD_MASK;
  const uint32_t mask = 1u << (id & BIT_MASK);

  uint32_t prev = NULL_CHUNK;
  uint32_t curr = *headPtr;
  while (curr != NULL_CHUNK && pool.poolMeta[curr].base < base) {
    prev = curr;
    curr = pool.poolMeta[curr].next;
  }
  if (curr == NULL_CHUNK || pool.poolMeta[curr].base != base) {
    return false;
  }
  uint32_t w = pool.poolBits[curr].words[lane];
  int cleared = 0;
  if (lane == wordIdx) {
    cleared = ((w & mask) != 0u) ? 1 : 0;
    w &= ~mask;
    pool.poolBits[curr].words[lane] = w;
  }
  bool wasSet =
      __shfl_sync(FULL_WARP_MASK, cleared, static_cast<int>(wordIdx)) != 0;
  if (wasSet && !__any_sync(FULL_WARP_MASK, w != 0u)) {
    if (lane == 0u) {
      uint32_t next = pool.poolMeta[curr].next;
      if (prev == NULL_CHUNK) {
        *headPtr = next;
      } else {
        pool.poolMeta[prev].next = next;
      }
      detail::pushFreeChainLane0(curr, curr, pool);
    }
    __syncwarp(FULL_WARP_MASK);
  }
  return wasSet;
}

// ----------------------------------------------------------------------------
// 3. Core Warp-Cooperative Set Algebra (Extracted + Extended for CS-PTA)
// ----------------------------------------------------------------------------

// Extracted from gpa.cu:
// Warp-cooperative in-place union (owner-writes on dstHeadPtr):
//   *dstHeadPtr |= srcHead
// Returns true across all lanes iff at least one new bit was added.
__device__ inline bool warpUnionWith(uint32_t lane, uint32_t* dstHeadPtr,
                                     uint32_t srcHead,
                                     const WarpSBVPoolView& pool) {
  bool changed = false;
  uint32_t s = srcHead;
  uint32_t d = *dstHeadPtr;
  uint32_t dPrev = NULL_CHUNK;

  while (s != NULL_CHUNK) {
    const uint32_t sBase = pool.poolMeta[s].base;
    while (d != NULL_CHUNK && pool.poolMeta[d].base < sBase) {
      dPrev = d;
      d = pool.poolMeta[d].next;
    }
    const uint32_t sWord = pool.poolBits[s].words[lane];
    if (d != NULL_CHUNK && pool.poolMeta[d].base == sBase) {
      const uint32_t oldW = pool.poolBits[d].words[lane];
      const uint32_t newW = oldW | sWord;
      if (newW != oldW) {
        pool.poolBits[d].words[lane] = newW;
      }
      if (__any_sync(FULL_WARP_MASK, newW != oldW)) {
        changed = true;
      }
      dPrev = d;
      d = pool.poolMeta[d].next;
    } else if (__any_sync(FULL_WARP_MASK, sWord != 0u)) {
      uint32_t nidx = warpAllocChunk(lane, sBase, d, pool);
      if (nidx == NULL_CHUNK) return changed;
      pool.poolBits[nidx].words[lane] = sWord;
      if (lane == 0u) {
        if (dPrev == NULL_CHUNK) {
          *dstHeadPtr = nidx;
        } else {
          pool.poolMeta[dPrev].next = nidx;
        }
      }
      dPrev = nidx;
      changed = true;
    }
    s = pool.poolMeta[s].next;
  }
  return changed;
}

// Warp-cooperative differential union (owner-writes on deltaHeadPtr, read-only
// on srcHead and totalHead):
//   *deltaHeadPtr |= (srcHead & ~totalHead)
// Returns true across all lanes iff at least one new bit was set in delta.
__device__ inline bool warpUnionDiffIntoDelta(uint32_t lane,
                                              uint32_t* deltaHeadPtr,
                                              uint32_t srcHead,
                                              uint32_t totalHead,
                                              const WarpSBVPoolView& pool) {
  bool changed = false;
  uint32_t s = srcHead;
  uint32_t t = totalHead;
  uint32_t d = *deltaHeadPtr;
  uint32_t dPrev = NULL_CHUNK;

  while (s != NULL_CHUNK) {
    const uint32_t sBase = pool.poolMeta[s].base;
    while (t != NULL_CHUNK && pool.poolMeta[t].base < sBase) {
      t = pool.poolMeta[t].next;
    }
    const bool hasT = (t != NULL_CHUNK && pool.poolMeta[t].base == sBase);

    const uint32_t sWord = pool.poolBits[s].words[lane];
    const uint32_t tWord = hasT ? pool.poolBits[t].words[lane] : 0u;
    const uint32_t diff = sWord & ~tWord;

    if (__any_sync(FULL_WARP_MASK, diff != 0u)) {
      while (d != NULL_CHUNK && pool.poolMeta[d].base < sBase) {
        dPrev = d;
        d = pool.poolMeta[d].next;
      }
      if (d != NULL_CHUNK && pool.poolMeta[d].base == sBase) {
        const uint32_t oldW = pool.poolBits[d].words[lane];
        const uint32_t newW = oldW | diff;
        if (newW != oldW) {
          pool.poolBits[d].words[lane] = newW;
        }
        if (__any_sync(FULL_WARP_MASK, newW != oldW)) {
          changed = true;
        }
        dPrev = d;
        d = pool.poolMeta[d].next;
      } else {
        uint32_t nidx = warpAllocChunk(lane, sBase, d, pool);
        if (nidx == NULL_CHUNK) return changed;
        pool.poolBits[nidx].words[lane] = diff;
        if (lane == 0u) {
          if (dPrev == NULL_CHUNK) {
            *deltaHeadPtr = nidx;
          } else {
            pool.poolMeta[dPrev].next = nidx;
          }
        }
        dPrev = nidx;
        changed = true;
      }
    }
    s = pool.poolMeta[s].next;
  }
  return changed;
}

// Fused type/context-filtered union (no temporary allocation):
//   *dstHeadPtr |= (srcHead & filterHead)
// Ideal for cast filtering, virtual call dispatch, and subtype-guarded edges.
__device__ inline bool warpUnionFiltered(uint32_t lane, uint32_t* dstHeadPtr,
                                         uint32_t srcHead, uint32_t filterHead,
                                         const WarpSBVPoolView& pool) {
  bool changed = false;
  uint32_t s = srcHead;
  uint32_t f = filterHead;
  uint32_t d = *dstHeadPtr;
  uint32_t dPrev = NULL_CHUNK;

  while (s != NULL_CHUNK && f != NULL_CHUNK) {
    const uint32_t sBase = pool.poolMeta[s].base;
    const uint32_t fBase = pool.poolMeta[f].base;
    if (sBase < fBase) {
      s = pool.poolMeta[s].next;
      continue;
    }
    if (fBase < sBase) {
      f = pool.poolMeta[f].next;
      continue;
    }
    const uint32_t masked =
        pool.poolBits[s].words[lane] & pool.poolBits[f].words[lane];
    if (__any_sync(FULL_WARP_MASK, masked != 0u)) {
      while (d != NULL_CHUNK && pool.poolMeta[d].base < sBase) {
        dPrev = d;
        d = pool.poolMeta[d].next;
      }
      if (d != NULL_CHUNK && pool.poolMeta[d].base == sBase) {
        const uint32_t oldW = pool.poolBits[d].words[lane];
        const uint32_t newW = oldW | masked;
        if (newW != oldW) {
          pool.poolBits[d].words[lane] = newW;
        }
        if (__any_sync(FULL_WARP_MASK, newW != oldW)) {
          changed = true;
        }
        dPrev = d;
        d = pool.poolMeta[d].next;
      } else {
        uint32_t nidx = warpAllocChunk(lane, sBase, d, pool);
        if (nidx == NULL_CHUNK) return changed;
        pool.poolBits[nidx].words[lane] = masked;
        if (lane == 0u) {
          if (dPrev == NULL_CHUNK) {
            *dstHeadPtr = nidx;
          } else {
            pool.poolMeta[dPrev].next = nidx;
          }
        }
        dPrev = nidx;
        changed = true;
      }
    }
    s = pool.poolMeta[s].next;
    f = pool.poolMeta[f].next;
  }
  return changed;
}

// Fused filtered differential union for semi-naive CS-PTA:
//   *deltaHeadPtr |= ((srcHead & filterHead) & ~totalHead)
__device__ inline bool warpUnionDiffFiltered(uint32_t lane,
                                             uint32_t* deltaHeadPtr,
                                             uint32_t srcHead,
                                             uint32_t filterHead,
                                             uint32_t totalHead,
                                             const WarpSBVPoolView& pool) {
  bool changed = false;
  uint32_t s = srcHead;
  uint32_t f = filterHead;
  uint32_t t = totalHead;
  uint32_t d = *deltaHeadPtr;
  uint32_t dPrev = NULL_CHUNK;

  while (s != NULL_CHUNK && f != NULL_CHUNK) {
    const uint32_t sBase = pool.poolMeta[s].base;
    const uint32_t fBase = pool.poolMeta[f].base;
    if (sBase < fBase) {
      s = pool.poolMeta[s].next;
      continue;
    }
    if (fBase < sBase) {
      f = pool.poolMeta[f].next;
      continue;
    }
    while (t != NULL_CHUNK && pool.poolMeta[t].base < sBase) {
      t = pool.poolMeta[t].next;
    }
    const bool hasT = (t != NULL_CHUNK && pool.poolMeta[t].base == sBase);
    const uint32_t tWord = hasT ? pool.poolBits[t].words[lane] : 0u;
    const uint32_t diff =
        (pool.poolBits[s].words[lane] & pool.poolBits[f].words[lane]) & ~tWord;

    if (__any_sync(FULL_WARP_MASK, diff != 0u)) {
      while (d != NULL_CHUNK && pool.poolMeta[d].base < sBase) {
        dPrev = d;
        d = pool.poolMeta[d].next;
      }
      if (d != NULL_CHUNK && pool.poolMeta[d].base == sBase) {
        const uint32_t oldW = pool.poolBits[d].words[lane];
        const uint32_t newW = oldW | diff;
        if (newW != oldW) {
          pool.poolBits[d].words[lane] = newW;
        }
        if (__any_sync(FULL_WARP_MASK, newW != oldW)) {
          changed = true;
        }
        dPrev = d;
        d = pool.poolMeta[d].next;
      } else {
        uint32_t nidx = warpAllocChunk(lane, sBase, d, pool);
        if (nidx == NULL_CHUNK) return changed;
        pool.poolBits[nidx].words[lane] = diff;
        if (lane == 0u) {
          if (dPrev == NULL_CHUNK) {
            *deltaHeadPtr = nidx;
          } else {
            pool.poolMeta[dPrev].next = nidx;
          }
        }
        dPrev = nidx;
        changed = true;
      }
    }
    s = pool.poolMeta[s].next;
    f = pool.poolMeta[f].next;
  }
  return changed;
}

// In-place subtraction (e.g., strong updates / kill sets in flow-sensitive or
// context-sensitive PTA):
//   *dstHeadPtr &= ~subHead
// Automatically unlinks and recycles any chunk that becomes all-zero.
__device__ inline bool warpSubInPlace(uint32_t lane, uint32_t* dstHeadPtr,
                                      uint32_t subHead,
                                      const WarpSBVPoolView& pool) {
  bool changed = false;
  uint32_t d = *dstHeadPtr;
  uint32_t dPrev = NULL_CHUNK;
  uint32_t s = subHead;

  while (d != NULL_CHUNK && s != NULL_CHUNK) {
    const uint32_t dBase = pool.poolMeta[d].base;
    const uint32_t sBase = pool.poolMeta[s].base;
    if (dBase < sBase) {
      dPrev = d;
      d = pool.poolMeta[d].next;
      continue;
    }
    if (sBase < dBase) {
      s = pool.poolMeta[s].next;
      continue;
    }
    const uint32_t oldW = pool.poolBits[d].words[lane];
    const uint32_t newW = oldW & ~pool.poolBits[s].words[lane];
    const uint32_t dNext = pool.poolMeta[d].next;

    if (__any_sync(FULL_WARP_MASK, newW != oldW)) {
      changed = true;
      if (__any_sync(FULL_WARP_MASK, newW != 0u)) {
        pool.poolBits[d].words[lane] = newW;
        dPrev = d;
      } else {
        // Chunk became completely empty -> unlink & recycle
        if (lane == 0u) {
          if (dPrev == NULL_CHUNK) {
            *dstHeadPtr = dNext;
          } else {
            pool.poolMeta[dPrev].next = dNext;
          }
          detail::pushFreeChainLane0(d, d, pool);
        }
        __syncwarp(FULL_WARP_MASK);
      }
    } else {
      dPrev = d;
    }
    d = dNext;
    s = pool.poolMeta[s].next;
  }
  return changed;
}

// Materializes intersection into an empty *dstHeadPtr: *dstHeadPtr = a & b.
// Returns true iff the resulting intersection is non-empty.
__device__ inline bool warpIntersect(uint32_t lane, uint32_t* dstHeadPtr,
                                     uint32_t aHead, uint32_t bHead,
                                     const WarpSBVPoolView& pool) {
  if (lane == 0u) *dstHeadPtr = NULL_CHUNK;
  __syncwarp(FULL_WARP_MASK);

  uint32_t a = aHead;
  uint32_t b = bHead;
  uint32_t tail = NULL_CHUNK;
  bool nonEmpty = false;

  while (a != NULL_CHUNK && b != NULL_CHUNK) {
    const uint32_t aBase = pool.poolMeta[a].base;
    const uint32_t bBase = pool.poolMeta[b].base;
    if (aBase < bBase) {
      a = pool.poolMeta[a].next;
      continue;
    }
    if (bBase < aBase) {
      b = pool.poolMeta[b].next;
      continue;
    }
    const uint32_t inter =
        pool.poolBits[a].words[lane] & pool.poolBits[b].words[lane];
    if (__any_sync(FULL_WARP_MASK, inter != 0u)) {
      uint32_t nidx = warpAllocChunk(lane, aBase, NULL_CHUNK, pool);
      if (nidx == NULL_CHUNK) return nonEmpty;
      pool.poolBits[nidx].words[lane] = inter;
      if (lane == 0u) {
        if (tail == NULL_CHUNK) {
          *dstHeadPtr = nidx;
        } else {
          pool.poolMeta[tail].next = nidx;
        }
      }
      tail = nidx;
      nonEmpty = true;
    }
    a = pool.poolMeta[a].next;
    b = pool.poolMeta[b].next;
  }
  return nonEmpty;
}

// Fast zero-allocation alias check: returns true iff (a & b) != empty.
__device__ inline bool warpIntersectNonEmpty(uint32_t lane, uint32_t aHead,
                                             uint32_t bHead,
                                             const WarpSBVPoolView& pool) {
  uint32_t a = aHead;
  uint32_t b = bHead;
  while (a != NULL_CHUNK && b != NULL_CHUNK) {
    const uint32_t aBase = pool.poolMeta[a].base;
    const uint32_t bBase = pool.poolMeta[b].base;
    if (aBase < bBase) {
      a = pool.poolMeta[a].next;
    } else if (bBase < aBase) {
      b = pool.poolMeta[b].next;
    } else {
      const uint32_t inter =
          pool.poolBits[a].words[lane] & pool.poolBits[b].words[lane];
      if (__any_sync(FULL_WARP_MASK, inter != 0u)) {
        return true;
      }
      a = pool.poolMeta[a].next;
      b = pool.poolMeta[b].next;
    }
  }
  return false;
}

// Range / context-slice query: returns true iff any bit in [loId, hiId) is set.
// Useful when IDs are packed by context (packCtxId) or type range.
__device__ inline bool warpHasAnyInRange(uint32_t lane, uint32_t head,
                                         uint32_t loId, uint32_t hiId,
                                         const WarpSBVPoolView& pool) {
  if (loId >= hiId || head == NULL_CHUNK) return false;
  const uint32_t loBase = loId >> CHUNK_SHIFT;
  const uint32_t hiBase = (hiId - 1u) >> CHUNK_SHIFT;

  uint32_t curr = head;
  while (curr != NULL_CHUNK && pool.poolMeta[curr].base < loBase) {
    curr = pool.poolMeta[curr].next;
  }
  while (curr != NULL_CHUNK && pool.poolMeta[curr].base <= hiBase) {
    const uint32_t base = pool.poolMeta[curr].base;
    const uint32_t wordStart = (base << CHUNK_SHIFT) + (lane << WORD_SHIFT);
    const uint32_t wordEnd = wordStart + BITS_PER_WORD;

    uint32_t mask = 0xFFFFFFFFu;
    if (wordEnd <= loId || wordStart >= hiId) {
      mask = 0u;
    } else {
      if (wordStart < loId) {
        mask &= (~0u << (loId - wordStart));
      }
      if (wordEnd > hiId) {
        mask &= (~0u >> (wordEnd - hiId));
      }
    }
    const uint32_t hit = pool.poolBits[curr].words[lane] & mask;
    if (__any_sync(FULL_WARP_MASK, hit != 0u)) {
      return true;
    }
    curr = pool.poolMeta[curr].next;
  }
  return false;
}

// ----------------------------------------------------------------------------
// 4. Predicates, Cardinality & Hashing (for Cycle Detection / Hash-Consing)
// ----------------------------------------------------------------------------

// Returns true iff a is a subset of b: (a & ~b) == empty.
__device__ inline bool warpIsSubsetOf(uint32_t lane, uint32_t aHead,
                                      uint32_t bHead,
                                      const WarpSBVPoolView& pool) {
  uint32_t a = aHead;
  uint32_t b = bHead;
  while (a != NULL_CHUNK) {
    const uint32_t aBase = pool.poolMeta[a].base;
    while (b != NULL_CHUNK && pool.poolMeta[b].base < aBase) {
      b = pool.poolMeta[b].next;
    }
    const bool hasB = (b != NULL_CHUNK && pool.poolMeta[b].base == aBase);
    const uint32_t aWord = pool.poolBits[a].words[lane];
    const uint32_t bWord = hasB ? pool.poolBits[b].words[lane] : 0u;
    if (__any_sync(FULL_WARP_MASK, (aWord & ~bWord) != 0u)) {
      return false;
    }
    a = pool.poolMeta[a].next;
  }
  return true;
}

// Exact set equality (relies on canonical no-empty-chunk invariant).
// Useful for online cycle detection / variable equivalence in CS-PTA.
__device__ inline bool warpEquals(uint32_t lane, uint32_t aHead, uint32_t bHead,
                                  const WarpSBVPoolView& pool) {
  uint32_t a = aHead;
  uint32_t b = bHead;
  while (a != NULL_CHUNK && b != NULL_CHUNK) {
    if (pool.poolMeta[a].base != pool.poolMeta[b].base) {
      return false;
    }
    const uint32_t diff =
        pool.poolBits[a].words[lane] ^ pool.poolBits[b].words[lane];
    if (__any_sync(FULL_WARP_MASK, diff != 0u)) {
      return false;
    }
    a = pool.poolMeta[a].next;
    b = pool.poolMeta[b].next;
  }
  return (a == NULL_CHUNK && b == NULL_CHUNK);
}

// Exact cardinality |S| using hardware __popc + warp shuffle reduction.
// Returns the same total count on all 32 lanes.
__device__ inline uint32_t warpPopcount(uint32_t lane, uint32_t head,
                                        const WarpSBVPoolView& pool) {
  uint32_t sum = 0u;
  uint32_t curr = head;
  while (curr != NULL_CHUNK) {
    sum += static_cast<uint32_t>(__popc(pool.poolBits[curr].words[lane]));
    curr = pool.poolMeta[curr].next;
  }
#pragma unroll
  for (int offset = 16; offset > 0; offset >>= 1) {
    sum += __shfl_down_sync(FULL_WARP_MASK, sum, offset);
  }
  return __shfl_sync(FULL_WARP_MASK, sum, 0);
}

// 64-bit structural hash of a canonical WarpSBV (for hash-consing or fast
// equivalence pre-filtering across contexts). Returns same hash on all lanes.
__device__ inline uint64_t warpHash(uint32_t lane, uint32_t head,
                                    const WarpSBVPoolView& pool) {
  uint64_t h = 0x9E3779B97F4A7C15ULL ^ (static_cast<uint64_t>(lane) * 0xBF58476D1CE4E5B9ULL);
  uint32_t curr = head;
  while (curr != NULL_CHUNK) {
    uint64_t base = static_cast<uint64_t>(pool.poolMeta[curr].base);
    uint64_t w = static_cast<uint64_t>(pool.poolBits[curr].words[lane]);
    uint64_t x = (base << 32) ^ w;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    h ^= x ^ (x >> 31);
    h = (h * 0x100000001B3ULL) + 0x517CC1B727220A95ULL;
    curr = pool.poolMeta[curr].next;
  }
  // Combine across all 32 lanes via XOR-rotate reduction
#pragma unroll
  for (int offset = 16; offset > 0; offset >>= 1) {
    uint32_t lo = static_cast<uint32_t>(h);
    uint32_t hi = static_cast<uint32_t>(h >> 32);
    uint32_t oLo = __shfl_xor_sync(FULL_WARP_MASK, lo, offset);
    uint32_t oHi = __shfl_xor_sync(FULL_WARP_MASK, hi, offset);
    uint64_t other = (static_cast<uint64_t>(oHi) << 32) | oLo;
    h ^= (other * 0x9E3779B97F4A7C15ULL) ^ (other >> 17);
  }
  return h;
}

// ----------------------------------------------------------------------------
// 5. Bit Iteration & Compact Frontier Extraction
// ----------------------------------------------------------------------------

// Single-thread bit iteration (extracted pattern from gpa.cu kernelRules4And5).
template <typename Fn>
__device__ inline void ownerForEachBit(uint32_t head,
                                       const WarpSBVPoolView& pool, Fn&& fn) {
  uint32_t curr = head;
  while (curr != NULL_CHUNK) {
    const uint32_t baseOff = pool.poolMeta[curr].base << CHUNK_SHIFT;
    for (uint32_t w = 0; w < WORDS_PER_CHUNK; ++w) {
      uint32_t word = pool.poolBits[curr].words[w];
      while (word != 0u) {
        uint32_t bit = static_cast<uint32_t>(__ffs(static_cast<int>(word)) - 1);
        fn(baseOff + (w << WORD_SHIFT) + bit);
        word &= (word - 1u);
      }
    }
    curr = pool.poolMeta[curr].next;
  }
}

// Warp-cooperative bit iteration: each lane iterates its own 32-bit word in
// parallel (32x higher throughput than lane-0 iteration for dense chunks).
// Note: `fn(elemId)` is invoked only by lanes that have set bits; do NOT call
// full-warp sync intrinsics inside `fn`.
template <typename Fn>
__device__ inline void warpForEachBit(uint32_t lane, uint32_t head,
                                      const WarpSBVPoolView& pool, Fn&& fn) {
  uint32_t curr = head;
  while (curr != NULL_CHUNK) {
    const uint32_t baseOff =
        (pool.poolMeta[curr].base << CHUNK_SHIFT) + (lane << WORD_SHIFT);
    uint32_t word = pool.poolBits[curr].words[lane];
    while (word != 0u) {
      uint32_t bit = static_cast<uint32_t>(__ffs(static_cast<int>(word)) - 1);
      fn(baseOff + bit);
      word &= (word - 1u);
    }
    curr = pool.poolMeta[curr].next;
  }
}

// Cooperatively extracts all set element IDs into `outBuf` using one atomicAdd
// per chunk (warp prefix-sum of __popc). Returns number of elements written.
__device__ inline uint32_t warpExtractElements(
    uint32_t lane, uint32_t head, const WarpSBVPoolView& pool, uint32_t* outBuf,
    uint32_t* outCount, uint32_t outCap) {
  uint32_t totalWritten = 0u;
  uint32_t curr = head;
  while (curr != NULL_CHUNK) {
    const uint32_t baseOff =
        (pool.poolMeta[curr].base << CHUNK_SHIFT) + (lane << WORD_SHIFT);
    uint32_t word = pool.poolBits[curr].words[lane];
    const uint32_t cnt = static_cast<uint32_t>(__popc(word));

    // Inclusive warp prefix sum
    uint32_t scan = cnt;
#pragma unroll
    for (int offset = 1; offset < 32; offset <<= 1) {
      uint32_t v = __shfl_up_sync(FULL_WARP_MASK, scan, offset);
      if (lane >= static_cast<uint32_t>(offset)) scan += v;
    }
    const uint32_t chunkTotal = __shfl_sync(FULL_WARP_MASK, scan, 31);
    const uint32_t laneOff = scan - cnt;

    if (chunkTotal > 0u) {
      uint32_t basePos = 0u;
      if (lane == 0u) {
        basePos = atomicAdd(outCount, chunkTotal);
      }
      basePos = __shfl_sync(FULL_WARP_MASK, basePos, 0);

      if (basePos + chunkTotal <= outCap) {
        uint32_t k = 0u;
        while (word != 0u) {
          uint32_t bit =
              static_cast<uint32_t>(__ffs(static_cast<int>(word)) - 1);
          outBuf[basePos + laneOff + k] = baseOff + bit;
          ++k;
          word &= (word - 1u);
        }
        totalWritten += chunkTotal;
      } else {
        if (lane == 0u && pool.oomFlag != nullptr) {
          atomicExch(pool.oomFlag, 1);
        }
        return totalWritten;
      }
    }
    curr = pool.poolMeta[curr].next;
  }
  return totalWritten;
}

// ============================================================================
// Ready-to-Use Batch Kernels for GPU Semi-Naive Pointer Analysis
// ============================================================================

// Batch differential pull along CSR reverse-copy edges:
// For each pull target `y = pullTargets[warpId]`, pulls `srcSets[x]` into
// `nextDelta[y]` against `totalSets[y]` for all `x` in `revEdges[y]`.
__global__ inline void kernelWarpPullDiffCSR(
    const uint32_t* pullTargets, uint32_t pullTargetCount,
    const uint32_t* revOffsets, const uint32_t* revSources,
    const uint32_t* srcSets, const uint32_t* totalSets, uint32_t* nextDelta,
    uint32_t* nextActive, uint32_t* nextActiveCount, WarpSBVPoolView pool) {
  const uint32_t warpId = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
  const uint32_t lane = threadIdx.x & 31u;
  if (warpId >= pullTargetCount) return;

  const uint32_t y = pullTargets[warpId];
  const uint32_t beg = revOffsets[y];
  const uint32_t end = revOffsets[y + 1];

  bool changed = false;
  for (uint32_t e = beg; e < end; ++e) {
    const uint32_t x = revSources[e];
    const uint32_t xHead = srcSets[x];
    if (xHead != NULL_CHUNK) {
      if (warpUnionDiffIntoDelta(lane, &nextDelta[y], xHead, totalSets[y],
                                 pool)) {
        changed = true;
      }
    }
  }
  if (lane == 0u && changed) {
    uint32_t pos = atomicAdd(nextActiveCount, 1u);
    nextActive[pos] = y;
  }
}

// Batch merge pass (extracted pattern from gpa.cu kernelRule1Pass2MergeWarp):
// Merges `nextDelta[y]` into `totalSets[y]`, moves `nextDelta[y]` to
// `deltaSets[y]`, and resets `nextDelta[y] = NULL_CHUNK`.
__global__ inline void kernelWarpMergeDelta(
    const uint32_t* activeNodes, uint32_t activeCount, uint32_t* totalSets,
    uint32_t* deltaSets, uint32_t* nextDelta, WarpSBVPoolView pool) {
  const uint32_t warpId = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
  const uint32_t lane = threadIdx.x & 31u;
  if (warpId >= activeCount) return;

  const uint32_t y = activeNodes[warpId];
  const uint32_t dHead = nextDelta[y];
  warpUnionWith(lane, &totalSets[y], dHead, pool);
  if (lane == 0u) {
    deltaSets[y] = dHead;
    nextDelta[y] = NULL_CHUNK;
  }
}

// Reclaims old `deltaSets[x]` chains into the pool free-list (or simply clears
// heads to NULL_CHUNK if freeListHead is null).
__global__ inline void kernelClearOrFreeDeltas(const uint32_t* activeNodes,
                                               uint32_t activeCount,
                                               uint32_t* deltaSets,
                                               WarpSBVPoolView pool) {
  uint32_t tid = blockIdx.x * blockDim.x + threadIdx.x;
  if (tid >= activeCount) return;
  const uint32_t x = activeNodes[tid];
  ownerFreeList(&deltaSets[x], pool);
}

// Computes exact points-to set cardinalities `counts[i] = |sets[i]|`.
__global__ inline void kernelWarpPopcountBatch(const uint32_t* sets,
                                               uint32_t numSets,
                                               uint32_t* counts,
                                               WarpSBVPoolView pool) {
  const uint32_t warpId = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
  const uint32_t lane = threadIdx.x & 31u;
  if (warpId >= numSets) return;

  uint32_t c = warpPopcount(lane, sets[warpId], pool);
  if (lane == 0u) {
    counts[warpId] = c;
  }
}

#endif  // __CUDACC__

// ============================================================================
// Host-Side Sparse Bit-Vector Builder & Compact GPU Pool Manager
// ============================================================================

// Host-side builder matching gpa.cu's `hostSetBit` & `extractBits` patterns.
class HostSBVPool {
 public:
  explicit HostSBVPool(size_t reserveChunks = 1024) {
    bits_.reserve(reserveChunks);
    meta_.reserve(reserveChunks);
  }

  // Inserts `id` into the set rooted at `head`. Returns true iff bit was 0->1.
  bool setBit(uint32_t& head, uint32_t id) {
    const uint32_t base = id >> CHUNK_SHIFT;
    const uint32_t wordIdx = (id >> WORD_SHIFT) & WORD_MASK;
    const uint32_t mask = 1u << (id & BIT_MASK);

    uint32_t prev = NULL_CHUNK;
    uint32_t curr = head;
    while (curr != NULL_CHUNK && meta_[curr].base < base) {
      prev = curr;
      curr = meta_[curr].next;
    }
    if (curr != NULL_CHUNK && meta_[curr].base == base) {
      uint32_t old = bits_[curr].words[wordIdx];
      bits_[curr].words[wordIdx] = old | mask;
      return (old & mask) == 0u;
    }
    uint32_t nidx = static_cast<uint32_t>(bits_.size());
    ChunkBits cb{};
    cb.words[wordIdx] = mask;
    bits_.push_back(cb);
    meta_.push_back({base, curr});
    if (prev == NULL_CHUNK) {
      head = nidx;
    } else {
      meta_[prev].next = nidx;
    }
    return true;
  }

  bool testBit(uint32_t head, uint32_t id) const {
    const uint32_t base = id >> CHUNK_SHIFT;
    const uint32_t wordIdx = (id >> WORD_SHIFT) & WORD_MASK;
    const uint32_t mask = 1u << (id & BIT_MASK);
    uint32_t curr = head;
    while (curr != NULL_CHUNK && meta_[curr].base < base) {
      curr = meta_[curr].next;
    }
    if (curr != NULL_CHUNK && meta_[curr].base == base) {
      return (bits_[curr].words[wordIdx] & mask) != 0u;
    }
    return false;
  }

  void extractSet(uint32_t head, std::vector<uint32_t>& out) const {
    out.clear();
    uint32_t curr = head;
    while (curr != NULL_CHUNK) {
      const uint32_t baseOff = meta_[curr].base << CHUNK_SHIFT;
      for (uint32_t w = 0; w < WORDS_PER_CHUNK; ++w) {
        uint32_t word = bits_[curr].words[w];
        while (word != 0u) {
#if defined(__GNUC__) || defined(__clang__)
          uint32_t bit = static_cast<uint32_t>(__builtin_ctz(word));
#else
          uint32_t bit = 0u;
          while (((word >> bit) & 1u) == 0u) ++bit;
#endif
          out.push_back(baseOff + (w << WORD_SHIFT) + bit);
          word &= (word - 1u);
        }
      }
      curr = meta_[curr].next;
    }
  }

  uint32_t popcount(uint32_t head) const {
    uint32_t total = 0u;
    uint32_t curr = head;
    while (curr != NULL_CHUNK) {
      for (uint32_t w = 0; w < WORDS_PER_CHUNK; ++w) {
#if defined(__GNUC__) || defined(__clang__)
        total += static_cast<uint32_t>(__builtin_popcount(bits_[curr].words[w]));
#else
        uint32_t x = bits_[curr].words[w];
        while (x) {
          x &= (x - 1u);
          ++total;
        }
#endif
      }
      curr = meta_[curr].next;
    }
    return total;
  }

  void clear() {
    bits_.clear();
    meta_.clear();
  }

  std::vector<ChunkBits>& bits() { return bits_; }
  const std::vector<ChunkBits>& bits() const { return bits_; }
  std::vector<ChunkMeta>& meta() { return meta_; }
  const std::vector<ChunkMeta>& meta() const { return meta_; }
  uint32_t numChunks() const { return static_cast<uint32_t>(bits_.size()); }

 private:
  std::vector<ChunkBits> bits_;
  std::vector<ChunkMeta> meta_;
};

#ifdef __CUDACC__

// RAII GPU Chunk Pool Manager.
// Supports optional ABA-safe free-list recycling (`enableFreeList = true`) and
// compact GPU -> CPU downloads that transfer only `usedChunks` (never the full
// pre-allocated capacity).
class WarpSBVPool {
 public:
  explicit WarpSBVPool(uint32_t capacity, bool enableFreeList = true)
      : cap_(capacity),
        enableFreeList_(enableFreeList),
        dBits_(capacity),
        dMeta_(capacity),
        dPoolPtr_(1),
        dOomFlag_(1) {
    uint32_t zero = 0u;
    dPoolPtr_.upload(&zero, 1);
    dOomFlag_.zero();
    if (enableFreeList_) {
      dFreeListHead_.allocate(1);
      uint64_t emptyHead = static_cast<uint64_t>(NULL_CHUNK);
      dFreeListHead_.upload(&emptyHead, 1);
    }
  }

  void uploadFromHost(const HostSBVPool& hostPool) {
    uint32_t used = hostPool.numChunks();
    if (used > cap_) {
      std::cerr << "WarpSBVPool::uploadFromHost: host chunks (" << used
                << ") exceed pool capacity (" << cap_ << ")\n";
      std::exit(EXIT_FAILURE);
    }
    if (used > 0u) {
      dBits_.upload(hostPool.bits().data(), used);
      dMeta_.upload(hostPool.meta().data(), used);
    }
    dPoolPtr_.upload(&used, 1);
    dOomFlag_.zero();
    if (enableFreeList_) {
      uint64_t emptyHead = static_cast<uint64_t>(NULL_CHUNK);
      dFreeListHead_.upload(&emptyHead, 1);
    }
  }

  // Compact GPU -> CPU copy: transfers only `usedChunks()` chunks.
  void downloadToHost(HostSBVPool& hostPool) const {
    uint32_t used = usedChunks();
    hostPool.bits().resize(used);
    hostPool.meta().resize(used);
    if (used > 0u) {
      dBits_.download(hostPool.bits().data(), used);
      dMeta_.download(hostPool.meta().data(), used);
    }
  }

  WarpSBVPoolView view() {
    return WarpSBVPoolView{
        dBits_.data(),
        dMeta_.data(),
        dPoolPtr_.data(),
        cap_,
        dOomFlag_.data(),
        enableFreeList_ ? dFreeListHead_.data() : nullptr,
    };
  }

  uint32_t usedChunks() const {
    uint32_t used = 0u;
    dPoolPtr_.download(&used, 1);
    return std::min(used, cap_);
  }

  bool isOom() const {
    int flag = 0;
    dOomFlag_.download(&flag, 1);
    return flag != 0;
  }

  uint32_t capacity() const { return cap_; }

 private:
  uint32_t cap_ = 0;
  bool enableFreeList_ = true;
  DeviceBuffer<ChunkBits> dBits_;
  DeviceBuffer<ChunkMeta> dMeta_;
  DeviceBuffer<uint32_t> dPoolPtr_;
  DeviceBuffer<int> dOomFlag_;
  DeviceBuffer<uint64_t> dFreeListHead_;
};

#endif  // __CUDACC__

}  // namespace sbv

#endif  // SBV_WARP_SBV_CUH
