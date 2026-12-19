# PLASMA (`Verification/Plasma`)

**PLASMA** (*Path-expression LLVM Abstract Static Machine*) is an abstract interpretation and property-checking framework for LLVM IR.

PLASMA combines algebraic path-expression / weak-topological-ordering fixpoint engines with two distinct execution modes:

1. **Native statement/instruction-wise abstract interpretation** (default, SMT-free)
2. **SymAbsAI SMT-backed symbolic abstraction** (`--symabs`, Z3-based)

---

## Two Execution Modes

| Aspect | Native Mode (Default) | SymAbs Mode (`--symabs`) |
|---|---|---|
| **Core Mechanism** | Instruction-by-instruction transfer (`Transition`) over custom C++ abstract domains | Whole-block / acyclic-fragment abstraction via `Verification/SymAbsAI` (`FragmentDecomposition` + Z3) |
| **SMT Solver** | None (pure lattice, interval, DBM, bitmask, and congruence arithmetic) | Z3 (bilateral / unilateral / OMT strongest-consequence transformers) |
| **Speed & Scalability** | Fast; suited for whole-program interprocedural scans and large C/C++ bitcode | Slower due to per-fragment SMT queries (bounded by `--symabs-timeout`) |
| **Domain Selection** | `--abstract-domain=<NativeDomain>` (40+ scalar, relational, product, and memory domains) | `--abstract-domain=<SymAbsDomain[,...]>` (`Interval`, `Zones`, `NumRels`, `RegionValues`, `MemRange`, etc.) |
| **Memory Model** | `RegionMemoryMap` + `PointerAbstractValue` + `HeapRegionOracle` (`lib/Alias`), plus relational cell lifting (`MemoryValueDomain`) | `RegionModel` (via `HeapRegionOracle`) or `BlockModel` (`ValidRegion`/`ConstRegion`/`MemRegion`/`NoAlias`) |
| **Interprocedural Analysis** | `IcfgInterpreter` / `WtoIcfgInterpreter` + `InterpretCallSummarizer` (context-sensitive cached summaries) | Top-down `IcfgInterpreter` / `WtoIcfgInterpreter` + `SymAbsContextCallSummarizer` |
| **Primary Public Headers** | `include/Verification/Plasma/Plasma.h`, `PropertyChecker.h` | `include/Verification/Plasma/PlasmaSymAbs.h`, `SymAbs/PlasmaSymAbsOptions.h` |

**Rule of thumb:** Start in **Native mode** (e.g., `Interval`, `Zone`, `PackedZone`, `PackedOctagon`, or `ZoneSplitWrapped`) for fast checking and scalable interprocedural sweeps; switch to **`--symabs`** on tricky scalar/bitvector/array-bound functions where SMT-derived fragment transformers pay off.

---

## Fixpoint Engines & Summarization

PLASMA separates abstract domain semantics from CFG/ICFG iteration and exposes two explicit fixpoint engines (`PlasmaEngineKind`):

1. **`Regex` (Default — `RegexDAG` / `DagInterpreter`)**
   - Inspired by algebraic program analysis and logical interpretation.
   - `ProcedureResources` builds a `ProcedureGraph`, compresses regular path expressions to Locations of Interest (LOIs) via Tarjan's path-expression algorithm into a `RegexDAG`, and evaluates transitions in topological order.
   - Loops (`Kleene star`) are solved by `FixpointLoopSummarizer`; pluggable `IFluid` policies (`NeverFluid`, `SizeLimitFluid`, `LogSizeWrapperFluid`, etc.) control abstraction frequency.
2. **`WTO` (`WtoInterpreter` / `WtoIcfgInterpreter`)**
   - Standard Bourdoncle weak-topological-ordering fixpoint iteration over the CFG/ICFG.
   - Shares the same `LoopFixpointOptions` (widening delay, static `ICmp`/`Switch` thresholds, bounded descending narrowing, 256-iteration safety cap with `LOOP_WIDENING_TOP_FALLBACKS`) and context-sensitive call-summary caching (`CallSummarizerOptions`).

At the interprocedural level, both engines support:
- Multi-entry analysis (`--entry`), module-wide error-location discovery (`--error-locations`), and property checking (`--check`).
- Context-sensitive functional call summarization (`maxCallCacheEntries`, opt-in recursive function summaries via `analyzeRecursiveFunctions`).
- Per-block precision/cost trade-offs via `BlockTransferPolicy` (instruction-by-instruction transfer vs. fast block-wise havoc).

---

## Mode 1: Native Statement-Wise Abstract Interpretation

Native mode applies sound, instruction-level abstract transformers directly on LLVM SSA values and abstract memory regions without invoking an SMT solver.

### Domain Catalog

#### Non-Relational & Bit-Level Numeric
- **`Interval`** (`IntervalState`): signed machine-integer ranges (`2..64` bits, `i1` tracked on `[0, 1]`).
- **`Wrapped` / `WrappedInterval`**: circular wraparound intervals over fixed bitwidths.
- **`SplitWrapped` / `SplitWrappedInterval`**: split signed/unsigned circular intervals that preserve precision across modular boundaries.
- **`KnownBits` / `TNum`**: per-bit ternary (`0` / `1` / unknown) bitmask tracking.
- **`Congruence`**: arbitrary-precision modular congruence ($x \equiv r \pmod m$).
- **`Gauge`**: counter-relative affine bounds ($c \cdot k + b$) for loops with monotonic nonnegative counters.

#### Relational Numeric
- **`Zone`** (`ZoneState`) and **`PackedZone`**: Split-DBM difference-bound matrices ($v_j - v_i \le c$, $l_i \le v_i \le u_i$) with copy-on-write storage, incremental/chromatic-Dijkstra closure, and potential-based feasibility checks. `PackedZone` adds variable packing / coalescing.
- **`Octagon`** (`OctagonState`) and **`PackedOctagon`**: unit-two-variable-per-inequality octagonal DBMs ($\pm v_i \pm v_j \le c$) with incremental quadratic closure and variable packing.

#### Reduced Products & Term Domains
- **`IntervalCongruence`**, **`WrappedCongruence`**, **`SplitWrappedCongruence`**, **`SplitWrappedKnownBits`**
- **`GaugeCongruence`**, **`GaugeSplitWrapped`**
- **`ZoneCongruence`**, **`ZoneSplitWrapped`**, **`PackedZoneSplitWrapped`**, **`ZoneSplitWrappedKnownBits`**, **`PackedZoneSplitWrappedKnownBits`**
- **`OctagonCongruence`**, **`OctagonSplitWrapped`**, **`PackedOctagonSplitWrapped`**, **`OctagonSplitWrappedKnownBits`**, **`PackedOctagonSplitWrappedKnownBits`**
- **`TermSplitWrapped`**: Herbrand term-equivalence + `SplitWrappedInterval` lifting.
- **`PartitionedInterval`**, **`PartitionedSplitWrapped`**: path/transition-partitioned wrappers (`PartitioningDomain`).

#### Relational Memory & Symbolic / Companion Domains
- **`MemoryPackedZone`**, **`MemoryPackedOctagon`**: `MemoryValueDomain<Base>` functor lifting exact singleton typed memory cells `(regionId, offset, size, type)` directly into relational `PackedZone` / `PackedOctagon` variables alongside `RegionMemoryMap`, range copy/fill (`memcpy`/`memset`), and adaptive smashing.

#### Bit-vector sound and view-product domains

The numerical layer also provides the two bit-vector domain families from
TR-1789 (*An Abstract Domain for Bit-Vector Inequalities*) and VMCAI'17
(*Sound Bit-Precise Numerical Domains*):

- **`BVS<Base>`**, **`FD<Base>`**, and **`BVSFD<Base, K>`** implement the
  VMCAI'17 bit-vector-sound finite-disjunctive framework:
  - Algorithm 1 (`WRAP`) with unwrapped mathematical-integer displacement
    (`shiftVar`) across `Octagon`, `Zone`, `PackedOctagon`, `PackedZone`, and
    `Interval`,
  - `FD_k` with omega-reduction (subsumption elimination), box-distance merging
    `D(a1, a2)`, `!=` disjunctive splitting, and terminating distance-matched
    powerset widening,
  - `BitVectorReinterpreter<Base, K>` implementing all 22 rules of Figure 5
    (`BVSFD_k[A[V; V']]`, `BVSFD_k^{INT}[A[t; V]]`, `DependentVoc_t`,
    `LazyWrap^{type}`, and lazy/eager relational composition), plus lazy
    unwrapped LLVM instruction transfers in `BVS::post` / `BVSFD::post`.
- **`M`**, **`E`**, **`I`**, and the view-product combinator **`V`**
  (`ViewProductDomain`) implement the TR-1789 domain hierarchy:
  - `E` uses canonical **Howell Normal Form** over `Z/(2^w)` (alongside
    Smith Normal Form with `2^v | c_i` consistency) for exact polynomial-time
    join (affine hull), meet, entailment, and existential projection.
  - `V` enforces explicit view-variable vocabularies `V2`, domain modulo
    view-constraint `C` (`A1|_C`), Principle 2 checks (`C ↓_{V1} = ⊤`), and
    Section 7's signedness view-selection heuristic (`s1 = r, s2 = r + 2^(w-1)`).
  - `BVME`, `BVI`, and `BVMI` compose `V` with EUF + endian-aware byte-overlap
    reduction (Alg. 1 + Example 6) and projected modular `ConstantRange`
    reduction (Alg. 2 + Example 7).
  - `BitVectorSymbolicAbstraction` provides Z3-backed symbolic concretization
    (`gammaHat*`) and exact best symbolic abstraction (`alphaHat*`) / semantic
    reduction (TR-1789 Section 6).

The command-line names `BVSOctagon`, `BVSFD2Octagon`, `BVSFD4Octagon`,
`BVSFD8Octagon`, `BVSZone`, `BVSFD2Zone`, `BVSFD4Zone`, `BVME`, `BVI`, and
`BVMI` expose the domains through `lotus-verify-plasma`. See
`lib/Verification/Plasma/Domain/Numeric/BitVector/README.md` for module layout,
structural limitations, and design trade-offs.
- **`Eq`** (`EqState`): equality equivalence classes.
- **`ExplicitValue`** (`ExplicitValueState`), **`Sign`**, **`SignExplicitValue`**: constant and sign propagation.
- **`NonZero`**, **`Uninitialized`**, **`Lifetime`**: lightweight safety companion domains (used automatically or standalone for null, uninitialized-read, use-after-free, and double-free checks).
- **`Reachability`**: pure boolean reachability (`isReachable()`, `isReachableInterprocedural()`).

### Native C++ Convenience APIs (`include/Verification/Plasma/Plasma.h`)

```cpp
#include "Verification/Plasma/Plasma.h"
#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"

auto AA = lotus::AliasAnalysisFactory::create(M, lotus::AAConfig::SeaDsa_CI());
lotus::plasma::PlasmaOptions options;
options.aliasAnalysis = AA.get();
options.engine = lotus::plasma::PlasmaEngineKind::Regex; // or Wto

// Intraprocedural query to return or a specific BasicBlock
auto state = lotus::plasma::analyzeToWithZoneDomain(
    F, targetBB, lotus::plasma::ZoneState(false), options);

// Or generic template API with any AbstractDomain<Transition, StateT>
// analyzeTo<StateT>(F, targetBB, initial, domain, options);
// analyzeInterproceduralTo<StateT>(M, entries, targetFn, targetBB, initial, domain, options);
```

### Native Memory Model & Comparison with CLAM

Native domains track pointers via `PointerAbstractValue` (separating null, non-null bases, symbolic offsets, allocation sizes, and alignment) and memory cells via `RegionMemoryMap` + `HeapRegionOracle` (`lib/Alias` / SeaDSA / SparrowAA / DyckAA):

| Aspect | CLAM (`third-party/verification/clam`) | Native PLASMA (`RegionMemoryMap` + `HeapRegionOracle` + `MemoryValueDomain`) |
|---|---|---|
| **Regions & Aliasing** | SeaDSA `HeapAbstraction` mapping each pointer to a single typed `Region` | `HeapRegionOracle` wrapping any `lib/Alias` backend (`seadsa-ci`, `seadsa`, `sparrow`, `sparrow-1cfa`, `sparrow-2cfa`, `dyck`, `off`) resolving pointers to sets of regions |
| **Scalar & Pointer Cells** | Crab region / array-adaptive / array-smashing domains | `RegionMemoryMap` tracks exact offset+width typed cells, pointer sets (`RegionPointerSetMap`), zero-init sets, stride-aware weak updates, and `memcpy`/`memmove`/`memset` |
| **Relational Memory** | Relational domains attach to disambiguated scalar ghost variables | `MemoryPackedZone` / `MemoryPackedOctagon` lift singleton cells into synthetic DBM vertices so constraints like `mem[p] <= len` survive stores & loads |
| **Unknown Writes & Atomics** | Conservative region havoc | Targeted invalidation (`getTargetedAtomicWrite`) preserves unrelated regions; read-only calls preserve memory |

For native interprocedural checks from `main`, `HeapRegionOracle` computes
CLAM-style scalar inputs and outputs for non-escaping integer globals and
constant-offset struct fields. Interval, KnownBits, SplitWrapped, Zone and
Octagon (including their packed variants) pass read-only fields as inputs,
take modified fields from the callee, and restore untouched fields from the
caller. An entry initializer is reusable at a load only when the field has
no possible writer in the entry's call closure. Escapes, overlapping fields,
opaque calls and unresolved targets prevent these refinements where relevant.

Bounds checks keep the allocation size and displacement together along each
supported `select`, PHI and constant GEP path. For internal functions whose
uses are all direct calls, the check can follow the actual arguments as well.
The minimum remaining byte count across all paths or SeaDSA allocation sites
is a lower bound: it can prove a small access fits but cannot by itself prove
a larger access fails, or that the pointer is non-null or live.

---

## Mode 2: SymAbsAI SMT-Backed Mode (`--symabs`)

When `--symabs` is passed (or when calling `analyzeSymAbs*()` in `include/Verification/Plasma/PlasmaSymAbs.h`), PLASMA uses `PlasmaSymAbsDomain` to wrap `Verification/SymAbsAI`'s `Analyzer` and Z3-backed fragment transformers inside PLASMA's `RegexDAG` / `WTO` engine and `SymAbsContextCallSummarizer`.

### SymAbsAI Domains (`--symabs --abstract-domain=<...>`)

Run `./build/bin/lotus-verify-plasma --list-domains` for the full registry. Commonly used SymAbsAI domains include:
- Numeric: `Interval`, `Interval/Pow2`, `Zones`, `NumRels` (`.Signed`, `.Unsigned`, `.Zero`), `Congruence`, `Equality`, `SimpleConstProp`
- Bit-level: `BitMask/Single`, `BitMask/Relational`
- Memory & Pointers: `RegionValues`, `MemRange`, `MemRange/Everywhere`, `ValidRegion`, `ConstRegion`, `VarRegion`, `MemRegion`, `NoAlias`
- Domains can be combined via comma separation: e.g. `--symabs --abstract-domain="Interval, Zones"`.

### Supported LLVM IR Subset (`validateLlvmSubset = true`)

Strict validation accepts C/C++ LLVM IR (typically after `VerificationPreprocess`, which runs by default in the CLI) containing:
- Scalar integers (`i1`–`i64`) and pointers (`double` optional via `PlasmaSymAbsOptions::allowDouble`)
- Control flow: `br`, `switch`, `phi`, `select`, `ret`
- Scalar arithmetic, bitwise ops, casts (`zext`, `sext`, `trunc`, `ptrtoint`, `inttoptr`, `bitcast`), `icmp`
- Memory operations: `alloca`, `load`, `store`, `getelementptr`

Unsupported constructs raise `std::invalid_argument` when `validateLlvmSubset` is enabled: vectors, first-class aggregates (`extractvalue`/`insertvalue`), exception handling (`invoke`, `landingpad`, `resume`, funclets), atomics/fences, `va_arg`, and `float` (`fptrunc`/`fpext`).

### SymAbs C++ API (`include/Verification/Plasma/PlasmaSymAbs.h`)

```cpp
#include "Verification/Plasma/PlasmaSymAbs.h"

lotus::plasma::PlasmaSymAbsOptions opts;
opts.abstractDomain = "Interval, Zones";
opts.representAllInstructions = true;
opts.wideningDelay = 20;
opts.solverTimeoutMs = 1000;

auto state = lotus::plasma::analyzeSymAbsInterproceduralToReturn(
    M, {entryFn}, targetFn, opts);
```

---

## Property Checking, Refinement & Diagnostics

`include/Verification/Plasma/PropertyChecker.h` (`analyzeFunctionProperties`, `analyzeInterproceduralProperties`) checks safety properties on top of either **Native mode** or **SymAbs mode (`useSymAbs = true`)**:

- **Runtime safety**: `assert`, `divzero`, `shift`, `overflow` (`nsw`), `uoverflow`
- **Memory safety**: `null`, `bof`, `uaf`, `double-free`, `uninitialized-read`, `alignment`, `ptrcompare`
- **Bundles**: `memsafety`, `memory-all`, `runtime`, `all`

After collecting invariant entry states at check blocks without inflating the CFG/RegexDAG, PLASMA steps each block linearly and optionally runs:
- **Forward-backward warning refinement (`BackwardWarningRefiner`, `--backward-refinement`)**: refines candidate warning sites backwards up to `--backward-refinement-depth` predecessors using `BackwardTransfer.h` and `LinearConstraints.h`.
- **Demand-driven context diagnosis (`ContextDiagnosis`, `--context-diagnosis`)**: diagnoses interprocedural warning/error sites along reachable calling contexts.

---

## Building & Testing

```bash
cmake --build build --target lotus-verify-plasma verification_tests -j8
./build/bin/tests/verification_tests --gtest_filter='Plasma*.*'
# or via CTest:
ctest --test-dir build -R "Plasma|VerificationPreprocess" --output-on-failure -j8
```
