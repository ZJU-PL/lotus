PLASMA Tool
===========

This page documents the ``lotus-verify-plasma`` verifier front-end in ``tools/verifier/plasma/``.

**Binary**: ``lotus-verify-plasma``

**Source**: ``tools/verifier/plasma/lotus-verify-plasma.cpp``

Analysis Modes
--------------

``lotus-verify-plasma`` supports two main analysis modes (plus pure reachability via ``--reachability``):

1. **Native statement/instruction-wise mode (default)**: Executes instruction-level transfers directly over C++ abstract domains (``Interval``, ``Zone``, ``PackedZone``, ``Octagon``, ``PackedOctagon``, ``SplitWrapped``, ``KnownBits``, ``Congruence``, ``Gauge``, reduced products, ``MemoryPackedZone``, ``MemoryPackedOctagon``, etc.) with **no SMT solver**. Fast and scalable across large interprocedural modules.
2. **SymAbsAI SMT mode (``--symabs``)**: Delegates whole-block / acyclic-fragment abstraction to ``Verification/SymAbsAI`` backed by Z3 (domains such as ``Interval``, ``Zones``, ``NumRels``, ``Congruence``, ``Equality``, ``BitMask/Single``, ``RegionValues``, ``MemRange``, ``ValidRegion``). More expensive per query, often tighter inside complex bitvector fragments.

Basic Usage
-----------

.. code-block:: bash

   # List every available Native and SymAbsAI domain
   ./build/bin/lotus-verify-plasma --list-domains

   # Mode 1 (Native statement-wise, default)
   ./build/bin/lotus-verify-plasma input.bc --function=foo --abstract-domain=Zone
   ./build/bin/lotus-verify-plasma input.bc --function=foo --block=loop.header --abstract-domain=PackedOctagon

   # Mode 1 (Native): interprocedural property checking with SeaDSA + backward refinement
   ./build/bin/lotus-verify-plasma input.bc --interprocedural --abstract-domain=PackedZone --alias-analysis=seadsa-ci --check=memsafety --backward-refinement

   # Switch fixpoint engine to Bourdoncle WTO
   ./build/bin/lotus-verify-plasma input.bc --engine=wto --abstract-domain=ZoneSplitWrapped

   # Mode 2 (SymAbsAI / Z3 SMT)
   ./build/bin/lotus-verify-plasma input.bc --symabs --abstract-domain="Interval, Zones" --widening-delay=20 --symabs-timeout=1000

Important Options
-----------------

Target & Inspection
^^^^^^^^^^^^^^^^^^^

- ``--function=<name>`` selects the target function (default: ``main`` when present, otherwise the first defined function).
- ``--block=<label>`` analyzes paths to a named block (or ``[idx]`` / ``#idx``) instead of function exit.
- ``--interprocedural`` traverses calls from ``--entry`` (default: ``--function`` / ``main``); use ``--entry=<name[,name...]>`` for multiple entries.
- ``--error-locations`` (with ``--interprocedural``) checks all module error sites (``__VERIFIER_error``, ``abort``, ``__assert_fail``, ``llvm.trap``, etc.).
- ``--list-functions``, ``--list-blocks``, and ``--list-domains`` inspect available functions, blocks, and registered domains.

Mode, Domain & Engine
^^^^^^^^^^^^^^^^^^^^^

- ``--symabs`` enables SMT-backed ``SymAbsAI`` mode (omit for Native statement-wise mode).
- ``--abstract-domain=<spec>`` chooses a Native domain (default ``Interval``; e.g. ``Zone``, ``PackedZone``, ``Octagon``, ``PackedOctagon``, ``SplitWrapped``, ``KnownBits``, ``Congruence``, ``Gauge``, ``MemoryPackedZone``, ``MemoryPackedOctagon``, ``both``) or comma-separated ``SymAbsAI`` domains when ``--symabs`` is passed.
- ``--reachability`` reports reachability only.
- ``--engine=regex|wto`` chooses between the ``RegexDAG`` path-expression engine (default) and Bourdoncle WTO iteration.
- ``--loop-widen-delay=<N>``, ``--no-narrowing``, ``--narrowing-iterations=<N>``, and ``--no-thresholds`` configure native loop fixpoint iteration.
- ``--max-call-cache=<N>`` bounds functional call summaries cached per callee; ``--interprocedural-recursive`` enables precise recursive SCC summarization.
- ``--max-relational-vars=<N>`` (default ``512``), ``--max-pack-size=<N>`` (default ``128``), ``--max-partitions=<N>`` (default ``32``), and ``--max-partition-key-vars=<N>`` (default ``8``) tune native domain capacity caps.

Preprocessing, Memory & Checking
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

- ``--preprocess`` / ``--no-preprocess`` controls ``VerificationPreprocess`` passes before analysis (default: on), alongside ``--devirt``, ``--peel-loops``, and ``--lower-unsigned-icmp``.
- ``--alias-analysis=<variant>`` selects the alias backend for region memory: ``seadsa-ci`` (default), ``seadsa``, ``sparrow``, ``sparrow-1cfa``, ``sparrow-2cfa``, ``dyck``, or ``off``.
- ``--check=<spec>`` checks ``assert``, ``divzero``, ``shift``, ``overflow``, ``uoverflow``, ``null``, ``bof``, ``uaf``, ``double-free``, ``uninitialized-read``, ``alignment``, ``ptrcompare``, ``memsafety``, ``memory-all``, ``runtime``, or ``all``; ``--check-verbose`` prints ``Safe`` and ``Unreachable`` sites too.
- ``--backward-refinement`` (with ``--backward-refinement-depth=<N>``) refines candidate warnings backwards along CFG predecessors.
- ``--context-diagnosis`` performs demand-driven calling-context diagnosis on interprocedural warning/error sites.

SymAbs-Specific Options
^^^^^^^^^^^^^^^^^^^^^^^

- ``--represent-all`` includes unnamed SSA instructions in the tracked state (enabled by default under ``--check --symabs``).
- ``--widening-delay=<N>`` (default ``20`` in CLI ``--symabs``) and ``--widening-frequency=<N>`` tune SMT widening.
- ``--symabs-timeout=<ms>`` sets the per-query Z3 timeout in milliseconds (default ``1000``, ``0`` = unlimited).
- ``--no-validate-subset`` disables strict LLVM subset checking in ``--symabs`` mode.

Diagnostics
^^^^^^^^^^^

- ``--log-level=none|error|warning|info|progress|debug|trace`` and ``--verbose`` control logging and pretty-printed invariant output.

See Also
--------

- :doc:`../../../verification/plasma` for the framework architecture, domain families, and C++ APIs.
- :doc:`../symabs-ai/index` for ``lotus-verify-symabs-ai``.
