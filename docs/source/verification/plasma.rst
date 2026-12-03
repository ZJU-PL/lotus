Plasma
======

Plasma stands for Path-expression LLVM Abstract Static Machine.

**Headers**: ``include/Verification/Plasma/``

**Implementation**: ``lib/Verification/Plasma/``

**Tool**: ``lotus-verify-plasma`` in ``tools/verifier/plasma/lotus-verify-plasma.cpp``

Overview
--------

Plasma performs symbolic interpretation over procedure graphs and regex-style DAG
summaries, with configurable abstract domains and "fluid" policies that control
when and how abstraction is applied.

Main components
---------------

- ``Procedure/`` builds procedure graphs and associated resources.
- ``Cfg/Transition`` models the transitions Plasma reasons about.
- ``RegexDag/`` contains the regex-to-DAG and compression infrastructure used
  for summary construction.
- ``Summarizers/`` computes loop and procedure summaries.
- ``Domain/`` provides abstract domains such as reachability, intervals,
  octagons, equalities, explicit values, and compound domains.
- ``Fluid/`` defines policies for controlling abstraction aggressiveness.
- ``Worklist/`` and ``Caches/`` support scalable summary computation.

Domain choices
--------------

The in-tree front-end exposes interval and octagon domains directly, and can
also delegate to SymAbs-backed symbolic abstraction.

Typical usage
-------------

.. code-block:: bash

   ./build/bin/lotus-verify-plasma program.bc
   ./build/bin/lotus-verify-plasma program.bc --function=foo --block=loop.header
   ./build/bin/lotus-verify-plasma program.bc --symabs --abstract-domain=Octagon
   ./build/bin/lotus-verify-plasma program.bc --reachability

Selecting an abstraction
------------------------

Intervals are a lightweight choice for single-variable bounds, while octagons
can retain relations expressible as sums and differences of two variables.
More expressive domains can improve a proof but also enlarge summaries and
increase solving time.  Start with a small domain and a specific function or
block when investigating a result, then broaden the scope once the modeled
transitions and abstraction policy have been checked.

See also
--------

- See :doc:`symabs-ai` for the SymAbs integration path.
- See :doc:`../tools/verifier/plasma/index` for the CLI-focused page.

Native numerical domain contract
--------------------------------

The property checker accepts ``Interval``, ``Wrapped`` (or
``WrappedInterval``), ``Octagon``, ``Congruence``, ``Gauge``, and the reduced
products ``IntervalCongruence``, ``WrappedCongruence``, ``OctagonCongruence``,
and ``GaugeCongruence``. Domain selection for the native property checker is
separate from selection of a SymAbs domain.

Native scalar intervals represent signed LLVM integer values of widths 2--64;
``i1`` values use 0 and 1. Unsigned instructions reinterpret the same bit patterns.
``MachineInteger.h`` uses LLVM ``ConstantRange`` for scalar arithmetic and casts,
including wraparound. Unsupported wider scalar results are conservatively
unknown; they are not truncated to 64 bits. Congruence moduli, remainders, CRT
intermediates, and linear-constraint coefficients use dynamically sized LLVM
integers and do not have this 64-bit coefficient limit.

Poison does not yet have a separate native abstract component. An operation
with no defined scalar result is conservatively made unknown rather than being
used to prune the execution. ``nsw`` relations are interpreted for defined
executions. Floating-point and vector operations are not numerical facts in
these native domains. Use the appropriate symbolic/backend analysis when those
semantics are needed.

Octagon normalization includes coherence, shortest paths, integer tightening,
and strengthening from unary bounds, including across graph components.
Unclosed left operands are retained for widening. Closure caches are invalidated
by assignments, and projection closes before forgetting variables. Finite
matrix storage still limits the representable coefficient range; bounds that
cannot be represented are conservatively omitted.

The numeric/congruence products exchange scalar bounds in both directions
between instructions, and reduce compatible region-memory facts. Reduction is
not fed back into the widening result, to preserve the termination guarantees
of the component widenings. Gauge memory retains affine bounds over counters;
its explicit counter initialization, increment, and forgetting operations also
transform those memory values. Gauge counters have nonnegative values and
nonnegative increments. Arbitrary conjunctions of different affine gauge bounds
and disconnected circular-interval intersections are not exact lattice meets;
these domains do not advertise ``supportsMeet()``. Clients must honor that flag.

Numerical operations for clients
--------------------------------

``Domain/NumericDomain.h`` provides a numerical adapter, independent of the
path interpreter's transition interface. It supports interval queries and
refinement, linear constraints, assignment, backward assignment, scalar
forgetting, projection, parallel renaming, and constraint export. Renaming must
be injective and preserve integer types; invalid requests throw
``std::invalid_argument``. Forgetting and projection preserve memory state.
Octagon renaming and projection retain relations among the surviving variables.
Backward unit-affine assignment substitutes through the closed octagon matrix,
including memory nodes and self assignments. Constant assignments refine the
post-state before projection, so relations to unchanged variables survive.
Assignment dispatches to the existing domain's representation: octagons retain
non-wrapping unit-affine relations (including self assignments), congruences
retain modular coefficients, gauges retain safe counter expressions, and wrapped
intervals retain circular ranges. Coefficients are normalized modulo the result
width before evaluation. General expressions still use a sound abstraction when
the chosen domain cannot represent their relations.

``LinearConstraints.h`` provides dependency-driven propagation with exact
coefficient arithmetic and a bounded number of constraint visits. Local interval
refinement schedules only dependent constraints; relational refiners also watch
indirect changes. Disequalities can exclude interval endpoints. LLVM affine expressions are expanded only when signed
overflow is excluded by flags or established operand bounds. Modular expressions
are not treated as ordinary mathematical equalities. Backward assignment uses
modular congruence preimages, circular range inversion for unit-affine operations,
and endpoint refinement for constant outputs and truncating assignments. A
uniform wrap by one fixed multiple of the modulus is treated as an affine map.
General constraints use mathematical propagation only after establishing that
one affine interpretation applies throughout the current input range.

Regex and WTO loop iteration share ``LoopFixpointOptions``. Widening delay,
thresholds, and bounded narrowing are supported. The default ascending resource
limit is 256 iterations; exhaustion yields top and increments
``LOOP_WIDENING_TOP_FALLBACKS``. A top fallback cannot establish a safety property
that the unknown state does not establish.

Validation
----------

``PlasmaDomainTest.cpp`` includes concrete bitvector comparisons (exhaustive pairs
at four bits and boundary cases at larger widths), congruence lattice laws and
large CRT examples, closure and projection regressions, constraint propagation,
product reduction, and counter/memory tests. These tests supplement the existing
property-checker, interprocedural, regex, WTO, and symbolic tests; finite tests
are regression evidence, not a proof of universal soundness.

.. code-block:: bash

   cmake --build build --target verification_tests -j4
   build/bin/tests/verification_tests --gtest_filter='Plasma*.*'

Memory effects and boundary validation
--------------------------------------

Native domains invalidate memory facts for unsupported memory writers, including
``atomicrmw`` and ``cmpxchg``, in both instruction-wise and block-wise transfer.
This also invalidates cached zero-initialization and relational memory facts;
previously loaded register values remain unchanged. Without a region oracle,
unknown writes conservatively invalidate the supplied memory environment.
Read-only calls preserve it. This accounts for the writes of atomic instructions;
it does not model concurrent thread interleavings.

Pointer intersection treats null as a separate alternative from non-null
base/offset/size tuples. GEP indices are sign-extended or truncated using the
target's pointer-index width, and offset arithmetic that exceeds the supported
range becomes unknown. Nonzero arithmetic on a null pointer is not treated as
another null pointer; nullable bases can require an unknown allocation base.
Congruence alignment respects explicit under-alignment on allocas and globals,
return alignment attributes, and recognized aligned-allocation arguments. An
unannotated allocator return has no hard-coded eight-byte alignment assumption.

Native congruence transfers intersect non-wrapping results with the machine
range before retaining large moduli. This prevents exponential coefficient
growth for repeated squaring while preserving arbitrary-precision arithmetic in
the underlying mathematical lattice. Invalid numerical API destinations and
non-integer expression variables are rejected with ``std::invalid_argument``;
integer division or remainder by zero throws ``std::domain_error``. Sparse zero
coefficients and expressions updated from themselves are supported.

``PlasmaDomainSoundnessTest.cpp`` adds deterministic finite-model checks: all
three-bit interval pairs for integer arithmetic, all four-bit circular interval
pairs for join/meet/widening containment, and nullable pointer lattice checks.
It also tests memory-write invalidation through the property checker, alignment,
target index widths, and coefficient-growth bounds. Run these focused checks
with ``--gtest_filter='PlasmaDomain*.*'`` on ``verification_tests``.

Existing-domain parity work
---------------------------

Mathematical interval primitives preserve single-sided and infinite bounds and
round unrepresentable finite bounds outward; machine wrapping remains the job
of the typed transfer layer. Congruence operators preserve algebraic identities,
join the finite set of defined shift counts, and distinguish signed from
unsigned division and remainder. Wrapped value operations and LLVM instruction
transfer share their arithmetic implementation, including explicit identities
where a generic range operation would lose precision.

``PlasmaExistingDomainParityTest.cpp`` checks these operations against concrete
values, tests dependency-driven propagation, and verifies relation-preserving
assignment and modular backward assignment. Wrapped comparison refinement
propagates through affine chains, two-operand addition/subtraction, and
extension/truncation casts using a bounded worklist.
Boolean conjunctions are revisited when another conjunct enables refinement.
Origin relations participate in inclusion checks and are invalidated when their
operands are redefined; static LLVM expression expansion requires a still-valid
producer definition. Potentially poisonous no-wrap definitions are not used as
unconditional forward relations for unrelated input guards. Circular narrowing
never enlarges the previous arc when an intersection is disconnected.

Eq, ExplicitValue, and NonZero provide state intersection, narrowing, copying,
projection, forgetting, and simultaneous injective renaming. Intersections retain
overlapping memory constraints and every access-width summary without applying
the forward-store eviction budget. Typed memory summaries describe naturally
aligned elements relative to the region base; unknown offsets retain their known
access width, and unaligned writes invalidate incompatible summaries. Function
return restoration copies caller-private constraints without replaying stores.

Reduced numerical/congruence products use a bounded worklist for scalars, exact
cells, and typed summaries, including affine Gauge memory and Octagon DBM cells.
``reduceWithStatus`` distinguishes a fixed point, bottom, and budget exhaustion.
Component widenings remain unreduced. Gauge call summaries preserve pointer and
affine return facts while separating counter interpretations across invocations;
narrowing refines the previous section using next-state projections.

Closed Octagon states use quadratic incremental closure for individual bound
updates, with differential tests against full closure. Extreme arithmetic bounds
fall back to full closure. Unary-bound encoding retains representable sides
independently, including ``INT64_MIN`` constraints.

These changes do not establish complete IKOS/CLAM parity. Gauge still lacks
general section alignment and richer symbolic-memory widening. Octagon storage
is dense; int64 bound storage and overflow-skipping full closure still lose
precision at extreme coefficients. Worklist reduction exchanges supported
projections rather than arbitrary relational constraints, and typed memory
summaries do not reconstruct values across different access widths.
