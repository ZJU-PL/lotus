Dataflow Tools
==============

This page documents the testing and comparison tools under ``tools/dataflow/``.
They are primarily intended for validating and comparing Lotus dataflow engines
over the same LLVM IR input.

Overview
--------

The front-ends focus on intraprocedural or IFDS-style benchmark runs and
emit machine-readable summaries that are easy to diff in tests.

lotus-dfa
---------

Differential-testing front-end that compares multiple engines on the same
analysis problem.

**Binary**: ``lotus-dfa``

**Source**: ``tools/dataflow/lotus-dfa-diff.cpp``

**Usage**:

.. code-block:: bash

   ./build/bin/lotus-dfa --analysis=reaching_defs input.bc
   ./build/bin/lotus-dfa --analysis=constant_prop --engine=all input.bc
   ./build/bin/lotus-dfa --analysis=reaching_defs --engine=ifds input.bc

Important options:

- ``--analysis=reaching_defs|uninitialized|constant_prop|available_exprs|reachable``
- ``--engine=elim|mono|ifds|all``
- ``--elim-method=state|adt-simple|adt-delayed``
- ``--out-dir=<dir>``

lotus-dfa-apa
-------------

Standalone front-end for the elimination-based APA engine.

**Binary**: ``lotus-dfa-apa``

**Source**: ``tools/dataflow/lotus-dfa-apa.cpp``

Supports the APA analysis space: the intraprocedural ``reachable``,
``reaching_defs``, ``uninitialized``, ``constant_prop``, ``available_exprs``,
``affine``, ``lockset``, ``nonnull``, and ``sign`` analyses, plus their
``inter_*`` interprocedural variants. ``--elim-method`` selects the elimination
solver variant, and ``--entry-function`` sets the entry point for
interprocedural runs.

Profiling-oriented dumps are available with:

- ``--dump-profile`` to emit CFG, solver, and path-expression summary metrics
- ``--dump-exprs`` to additionally emit per-instruction path-expression stats and serialized expressions

lotus-dfa-mono
--------------

Standalone front-end for the Mono engine.

**Binary**: ``lotus-dfa-mono``

**Source**: ``tools/dataflow/lotus-dfa-mono.cpp``

Supported analyses:

- ``liveness``
- ``reachable``
- ``constant_prop``
- ``uninitialized``

lotus-dfa-ifds
--------------

Standalone front-end for IFDS-based analyses.

**Binary**: ``lotus-dfa-ifds``

**Source**: ``tools/dataflow/lotus-dfa-ifds.cpp``

Supported analyses:

- ``reaching_defs``
- ``uninitialized``
- ``taint``

lotus-dfa-npa
--------------

Standalone front-end for the NPA (Newton Program Analysis) engine supporting
both intraprocedural and interprocedural analyses.

**Binary**: ``lotus-dfa-npa``

**Source**: ``tools/dataflow/lotus-dfa-npa.cpp``

**Usage**:

.. code-block:: bash

   lotus-dfa-npa [options] <bitcode file>
   lotus-dfa-npa --input-format=boolean [options] <Boolean program>

This is also the command-line entry point for verifying Boolean programs
(see below).

**Options**:

- ``<bitcode>``: positional, required, path to LLVM .bc or .ll file
- ``--out-dir <dir>``: string, default "", output directory (writes npa.txt)
- ``--stdout``: bool, default false, force output to terminal
- ``--analysis <name>``: string, default "liveness", one of: liveness, reaching_defs, reachable, inter_liveness, inter_reaching_defs, inter_uninitialized, inter_constant_prop, inter_interval, inter_nullability
- ``--solver <name>``: string, default "newton", newton or kleene (inter analyses require newton)
- ``--linear-solver <name>``: string, default "scc", scc, adaptive_scc, or tensor
- ``--newton-round <name>``: string, default "dense", one of dense, static, always_maybe, sparse; applies only to ``--solver=newton`` and also enables the Newton-round profile in the output
- ``--print-block-results``: bool, default false, print per-block or per-node facts
- ``--input-format <name>``: string, default "llvm", llvm or boolean

Boolean programs
~~~~~~~~~~~~~~~~

``--input-format=boolean`` switches to the Boolean-program frontend. The LLVM
analysis names do not apply there: leave ``--analysis`` unset or set
``--analysis=predicate``. Add ``--bp-entry <procedure>`` (default ``main``) and
``--bp-query <procedure>:<label>`` for a single label query.
``--bp-prepare-only`` parses and builds the NPA equations without solving them.
``--require-tensor`` fails unless a tensor linear-solve round runs, and
``--verify-solvers`` compares Kleene, SCC Newton, and tensor Newton; both
options apply only to Boolean input.

``[program] assertion_or_abort_reachable`` reports whether a failing
``assert`` or a true ``abortif`` is reachable from the entry procedure.
SLAM/SDV programs mark the violation with a ``SLIC_ERROR`` label instead, so
query that label directly, e.g.
``--bp-query=SLIC_ERROR_ROUTINE_14:SLIC_ERROR``.

NPA execution is serial. Shared Lotus libraries register the global
``-nworkers`` option in the binary, but it does not control NPA scheduling.

Intraprocedural analyses:

- ``liveness``
- ``reaching_defs``
- ``reachable``

Interprocedural analyses:

- ``inter_liveness``
- ``inter_reaching_defs``
- ``inter_uninitialized``
- ``inter_constant_prop``
- ``inter_interval`` (range analysis)
- ``inter_nullability`` (null-pointer analysis)

Output format:

.. code-block:: none

   [npa:<analysis>:<scope>:linear=<linear-solver>]
   FUNC <name>
     bb<N> IN: <comma-separated value ids>

lotus-dfa-wpds
--------------

Runs the WPDS liveness, constant-propagation, taint, and
uninitialized-variable clients with a runtime-selected solver.

.. code-block:: bash

   lotus-dfa-wpds input.bc --analysis=liveness --wpds-backend=legacy
   lotus-dfa-wpds input.bc --analysis=liveness \
     --wpds-backend=wali-swpds --wpds-stats
   lotus-dfa-wpds input.bc --analysis=liveness \
     --wpds-backend=wali-swpds --wpds-query-count=10 --wpds-stats \
     --summary-only

The backend values are ``legacy``, ``wali-fwpds``, and ``wali-swpds``.
``--wpds-verify-against-legacy`` compares all materialized observations before
printing a successful result. ``--wpds-query-count`` measures deterministic,
distinct boundary seeds on one prepared liveness model; one-time preparation
and cumulative query timings are reported separately.

lotus-demand-apa
----------------

Batch front-end for the demand-driven APA (Algebraic Program Analysis) engine
over Boolean programs.

**Binary**: ``lotus-demand-apa`` (requires ``-DLOTUS_ENABLE_DEMAND_APA=ON``)

**Source**: ``tools/dataflow/DemandAPA/``

**Usage**:

.. code-block:: bash

   ./build/bin/lotus-demand-apa TIMEOUT COUNT RESET dataset-root/

See :doc:`../../dataflow/demand_apa` for algorithm and option details.

See also
--------

- See :doc:`../../dataflow/apa`, :doc:`../../dataflow/demand_apa`,
  :doc:`../../dataflow/mono`, :doc:`../../dataflow/ifds_ide`,
  and :doc:`../../dataflow/npa` for the underlying engines.
