PLASMA
======

**PLASMA** (*Path-expression LLVM Abstract Static Machine*) is an abstract interpretation and property-checking framework for LLVM IR.

**Headers**: ``include/Verification/Plasma/``

**Implementation**: ``lib/Verification/Plasma/``

**Tool**: ``lotus-verify-plasma`` in ``tools/verifier/plasma/lotus-verify-plasma.cpp``

Overview
--------

PLASMA decouples fixpoint traversal and call summarization from the underlying abstract transfer semantics, and supports **two analysis modes**:

1. **Native statement/instruction-wise abstract interpretation (default)** — Executes instruction-by-instruction transitions directly over custom C++ abstract domains without any SMT solver.
2. **SymAbsAI SMT-backed symbolic abstraction (``--symabs``)** — Delegates whole-block / acyclic-fragment abstraction to ``Verification/SymAbsAI`` using Z3.

Comparing the Two Modes
-----------------------

.. list-table::
   :header-rows: 1
   :widths: 20 40 40

   * - Aspect
     - Native Mode (Default)
     - SymAbs Mode (``--symabs``)
   * - Transfer granularity
     - Statement / instruction-by-instruction (``Transition``) with optional per-block havoc (``BlockTransferPolicy``)
     - Acyclic CFG fragments (``FragmentDecomposition``) via strongest-consequence SMT synthesis
   * - Solver dependency
     - None (pure C++ lattice, DBM, bitmask, congruence, and pointer transfers)
     - Z3 SMT queries (bounded by ``--symabs-timeout``)
   * - Domains
     - 40+ native domains: ``Interval``, ``Zone``, ``PackedZone``, ``Octagon``, ``PackedOctagon``, ``SplitWrapped``, ``KnownBits``, ``Congruence``, ``Gauge``, reduced products, ``MemoryPackedZone``, ``MemoryPackedOctagon``, etc.
     - Registered ``SymAbsAI`` domains: ``Interval``, ``Zones``, ``NumRels``, ``Congruence``, ``Equality``, ``BitMask/Single``, ``RegionValues``, ``MemRange``, ``ValidRegion``, etc.
   * - Memory & aliasing
     - ``RegionMemoryMap`` + ``PointerAbstractValue`` + ``HeapRegionOracle`` (``lib/Alias``), plus relational cell lifting in ``MemoryValueDomain``
     - ``RegionModel`` (via ``HeapRegionOracle``) or ``BlockModel`` (``ValidRegion``, ``ConstRegion``, ``VarRegion``, ``MemRegion``, ``NoAlias``)
   * - Best suited for
     - Fast whole-program scans, scalable interprocedural safety checks, low-latency invariant inference
     - High per-fragment bitvector / algebraic precision where SMT query cost is acceptable
   * - Public C++ headers
     - ``Plasma.h``, ``PropertyChecker.h``
     - ``PlasmaSymAbs.h``, ``SymAbs/PlasmaSymAbsOptions.h``

Fixpoint Engines and Interprocedural Summarization
--------------------------------------------------

PLASMA provides two explicit fixpoint engines selectable via ``PlasmaEngineKind`` (CLI ``--engine=regex|wto``):

- **RegexDAG engine (default, ``PlasmaEngineKind::Regex``)**: Inspired by algebraic program analysis and logical interpretation (cf. *Ultimate Taipan*, TACAS 2020), ``ProcedureResources`` constructs a ``ProcedureGraph`` and compresses Tarjan path expressions to Locations of Interest (LOIs) into a ``RegexDAG``. ``DagInterpreter`` evaluates the DAG in topological order, resolving ``Kleene star`` loops via ``FixpointLoopSummarizer`` and controlling abstraction points with pluggable ``IFluid`` policies (e.g., ``NeverFluid``, ``SizeLimitFluid``).
- **Bourdoncle WTO engine (``PlasmaEngineKind::Wto``)**: ``WtoInterpreter`` and ``WtoIcfgInterpreter`` iterate over weak topological orderings of the CFG and ICFG without building regex DAGs.

Both engines share:

- ``LoopFixpointOptions``: configurable widening delay (``--loop-widen-delay``), static integer thresholds collected from ``ICmp`` and ``Switch`` instructions (``--no-thresholds``), bounded descending narrowing (``--narrowing-iterations``), and a default ascending cap of 256 iterations (exhaustion falls back cleanly to top and increments ``LOOP_WIDENING_TOP_FALLBACKS``).
- Interprocedural summarization (``InterpretCallSummarizer`` / ``SymAbsContextCallSummarizer``): context-sensitive functional summary caches bounded by ``maxCallCacheEntries``, with opt-in recursive SCC summarization (``--interprocedural-recursive``).
- Module-wide LOI gathering and demand-driven error/warning diagnosis.

Main Codebase Components
------------------------

- ``Procedure/`` — Builds procedure graphs and LOI overlays.
- ``Cfg/Transition`` — Models intraprocedural, return, summary, and enter-call transitions.
- ``RegexDag/`` — Path-expression to DAG construction and compression.
- ``Interpreter/`` — ``DagInterpreter``, ``IcfgInterpreter``, ``RegexInterpreter``, and ``WtoInterpreter``.
- ``Summarizers/`` — Loop and functional call summarizers, plus static loop threshold extraction.
- ``Domain/Core/`` — ``AbstractDomain``, ``NumericDomain`` adapter, ``MemoryValueDomain`` relational memory functor, ``ReducedProductDomain``, ``VarPackingDomain``, ``PartitioningDomain``, ``BackwardTransfer``.
- ``Domain/Numeric/`` — ``IntervalDomain``, ``ZoneDomain``, ``PackedZoneDomain``, ``OctagonDomain``, ``PackedOctagonDomain``, ``WrappedIntervalDomain``, ``SplitWrappedIntervalDomain``, ``KnownBitsDomain``, ``CongruenceDomain``, ``GaugeDomain``.
- ``Domain/Symbolic/`` — ``EqDomain``, ``ExplicitValueDomain``, ``SignDomain``, ``TermNumericDomain``, ``NonZeroDomain``, ``LifetimeDomain``, ``UninitializedDomain``.
- ``Domain/Primitives/`` — ``MachineInteger``, ``LinearConstraints``, ``ZoneMatrix``, ``OctagonMatrix``, ``PointerAbstractValue``, ``MemoryEffects``.
- ``SymAbs/`` — ``PlasmaSymAbsDomain`` and ``SymAbsCallSummarizer`` bridging to ``Verification/SymAbsAI``.
- ``Checker/`` — ``PropertyChecker``, ``BackwardWarningRefiner``, and ``ContextDiagnosis``.

Native Abstract Domains
-----------------------

``lotus-verify-plasma --list-domains`` prints every available Native and SymAbsAI domain. Key native categories include:

- **Non-relational & bit-level**: ``Interval``, ``Wrapped`` (``WrappedInterval``), ``SplitWrapped`` (``SplitWrappedInterval``), ``KnownBits`` (``TNum``), ``Congruence``, ``Gauge``.
- **Relational numeric**: ``Zone`` and ``PackedZone`` (Split-DBM difference constraints :math:`v_j - v_i \le c` plus unary bounds backed by ``ZoneMatrix`` with copy-on-write storage and chromatic-Dijkstra / incremental closure), and ``Octagon`` and ``PackedOctagon`` (unit two-variable inequalities :math:`\pm v_i \pm v_j \le c` with quadratic incremental closure).
- **Reduced products & term domains**: ``IntervalCongruence``, ``WrappedCongruence``, ``SplitWrappedCongruence``, ``SplitWrappedKnownBits``, ``GaugeCongruence``, ``GaugeSplitWrapped``, ``ZoneCongruence``, ``ZoneSplitWrapped``, ``PackedZoneSplitWrapped``, ``ZoneSplitWrappedKnownBits``, ``PackedZoneSplitWrappedKnownBits``, ``OctagonCongruence``, ``OctagonSplitWrapped``, ``PackedOctagonSplitWrapped``, ``OctagonSplitWrappedKnownBits``, ``PackedOctagonSplitWrappedKnownBits``, ``TermSplitWrapped``.
- **Relational memory & partitioning**: ``MemoryPackedZone`` and ``MemoryPackedOctagon`` (lifting singleton typed memory cells into relational DBM dimensions via ``MemoryValueDomain``), plus ``PartitionedInterval`` and ``PartitionedSplitWrapped``.
- **Symbolic & companion domains**: ``Eq``, ``ExplicitValue``, ``Sign``, ``SignExplicitValue``, ``NonZero``, ``Uninitialized``, ``Lifetime``, and ``Reachability``.

Typical CLI Usage
-----------------

.. code-block:: bash

   # List all native and SymAbsAI domains
   ./build/bin/lotus-verify-plasma --list-domains

   # Mode 1 (Native statement-wise): single function / block, no SMT
   ./build/bin/lotus-verify-plasma program.bc --function=foo --block=loop.header --abstract-domain=Zone

   # Mode 1 (Native): interprocedural property checking with SeaDSA region memory and backward refinement
   ./build/bin/lotus-verify-plasma program.bc --interprocedural --abstract-domain=PackedZone --alias-analysis=seadsa-ci --check=memsafety --backward-refinement

   # Switch fixpoint engine to Bourdoncle WTO
   ./build/bin/lotus-verify-plasma program.bc --engine=wto --abstract-domain=PackedOctagon

   # Mode 2 (SymAbsAI / Z3 SMT): fragment-based symbolic abstraction
   ./build/bin/lotus-verify-plasma program.bc --symabs --abstract-domain="Interval, Zones" --widening-delay=20 --symabs-timeout=1000

   # Pure reachability
   ./build/bin/lotus-verify-plasma program.bc --reachability

Selecting an Abstraction
------------------------

- Use ``Interval`` or ``SplitWrapped`` for fast scalar bounds; add ``KnownBits`` or ``Congruence`` when bitmasks, alignments, or strided loops matter.
- Use ``Zone`` / ``PackedZone`` when proofs depend on index differences (:math:`i < n`, :math:`j - i \le k`), or ``Octagon`` / ``PackedOctagon`` when sum constraints (:math:`i + j \le c`) are needed.
- Use ``MemoryPackedZone`` / ``MemoryPackedOctagon`` with an alias backend (``--alias-analysis=seadsa-ci`` or ``sparrow``) when scalar-to-memory relationships cross loads and stores.
- Use ``--symabs`` with ``Interval``, ``Zones``, ``NumRels``, or ``RegionValues`` when exact per-fragment bitvector semantics outweigh SMT latency.

C++ Library Usage
-----------------

Native Mode (``include/Verification/Plasma/Plasma.h``):

.. code-block:: cpp

   #include "Verification/Plasma/Plasma.h"
   #include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"

   auto aa = lotus::AliasAnalysisFactory::create(M, lotus::AAConfig::SeaDsa_CI());
   lotus::plasma::PlasmaOptions opts;
   opts.aliasAnalysis = aa.get();
   opts.engine = lotus::plasma::PlasmaEngineKind::Regex;

   auto state = lotus::plasma::analyzeToWithZoneDomain(
       F, targetBB, lotus::plasma::ZoneState(false), opts);

SymAbsAI Mode (``include/Verification/Plasma/PlasmaSymAbs.h``):

.. code-block:: cpp

   #include "Verification/Plasma/PlasmaSymAbs.h"

   lotus::plasma::PlasmaSymAbsOptions opts;
   opts.abstractDomain = "Interval, Zones";
   opts.representAllInstructions = true;
   opts.wideningDelay = 20;

   auto state = lotus::plasma::analyzeSymAbsInterproceduralToReturn(
       M, {entryFn}, targetFn, opts);

Property Checking and Refinement
--------------------------------

``PropertyChecker.h`` runs intraprocedural or interprocedural fixpoint analysis in either Native or SymAbs mode over check sites (``assert``, ``divzero``, ``shift``, ``overflow``, ``uoverflow``, ``null``, ``bof``, ``uaf``, ``double-free``, ``uninitialized-read``, ``alignment``, ``ptrcompare``, or bundles ``memsafety``, ``memory-all``, ``runtime``, ``all``).

- Check blocks are stepped linearly from their incoming fixpoint states so check instrumentation does not inflate the ``RegexDAG``.
- Native memory checks compose companion ``NonZeroDomain``, ``LifetimeDomain``, and ``UninitializedDomain`` states with the chosen numerical/memory domain.
- Optional post-fixpoint passes include **forward-backward warning refinement** (``--backward-refinement``, bounded by ``--backward-refinement-depth``) and **demand-driven calling-context diagnosis** (``--context-diagnosis``).

Native Soundness and Representation Contract
--------------------------------------------

- **Bitvector semantics**: Scalar integers cover widths ``2..64`` plus ``i1`` on ``[0, 1]`` using LLVM ``ConstantRange`` semantics in ``MachineInteger.h``; wider integers degrade conservatively to unknown. Unsigned instructions reinterpret the same bit patterns. Poison values are not pruned; ``nsw`` constraints are applied only where defined executions allow. Floating-point and vector values degrade to top in native domains.
- **Matrix & coefficient precision**: ``CongruenceDomain``, CRT intermediates, and ``LinearConstraints.h`` use arbitrary-precision LLVM integers. ``ZoneMatrix`` and ``OctagonMatrix`` use finite 64-bit weights; unrepresentable bounds are omitted conservatively and closure caches are invalidated on updates.
- **Reduced products**: Product domains exchange scalar bounds, bitmasks, congruences, and typed memory facts through a bounded reduction worklist without feeding reductions back into component widenings, preserving termination. Domains whose meets are incomplete (such as ``Gauge`` or disconnected circular arcs) accurately report ``supportsMeet() == false``.
- **Memory & pointers**: ``PointerAbstractValue`` separates ``null`` from non-null ``(base, offset, size)`` tuples, honors target pointer-index bitwidths in GEP arithmetic, and respects explicit alignment attributes without assuming fixed allocator alignment. Unsupported memory writers (including ``atomicrmw`` and ``cmpxchg``) invalidate targeted regions (or the whole memory state if no oracle is attached) while preserving unrelated stack/global facts when an oracle disambiguates targets.

Validation
----------

Unit suites under ``tests/unit/Verification/Plasma/`` cover differential bitvector checks, lattice laws, closure/projection invariants, memory-effect invalidation, backward refinement, property checking, and interprocedural Regex/WTO parity:

.. code-block:: bash

   cmake --build build --target verification_tests -j8
   ./build/bin/tests/verification_tests --gtest_filter='Plasma*.*'

See Also
--------

- :doc:`symabs-ai` for details on the ``SymAbsAI`` fragment-abstraction framework used in ``--symabs`` mode.
- :doc:`../tools/verifier/plasma/index` for the full ``lotus-verify-plasma`` CLI reference.
