Verification Frontend
=====================

BooleanProgram
--------------

**Location**: ``lib/Verification/Frontend/``

**Status**: Internal/Experimental — reachable through
``lotus-dfa-npa --input-format=boolean`` and the unit test, but not as a
dedicated end-user frontend.

A parser+lowerer for a Boolean/predicate program specification language
(Bebop/SATABS-style). Reads a textual format where programs consist of
predicates with procedures, control-flow statements, and BooleanExpr terms.
Lowers parsed programs to the NPA dataflow framework via
``PredicateProgramLowering``.

**Components**:
- ``BooleanProgramParser`` — recursive-descent parser (hand-written)
- ``BooleanProgram`` — AST data structures (Procedure, Statement, BooleanExpr, etc.)
- ``PredicateProgramLowering`` — lowers to NPA ``PredicateRelation``-based CFG

Used by ``lotus-dfa-npa`` (via ``NPABooleanDriver``) and by the unit test
``tests/unit/Verification/BooleanProgramFrontendTest.cpp``.

Command-line usage
------------------

This frontend has no binary of its own. To verify a Boolean program, run the
NPA dataflow driver in Boolean mode:

.. code-block:: bash

   # Is a failing assert or a true abortif reachable from main?
   lotus-dfa-npa --input-format=boolean --stdout program.bp

   # Is a label reachable from main?
   lotus-dfa-npa --input-format=boolean --stdout --bp-query=worker:ERROR program.bp

The ``[program] assertion_or_abort_reachable`` line covers ``assert`` and
``abortif``. SLAM/SDV-generated programs usually have no assertion. They mark
the violation with the label ``SLIC_ERROR`` in a procedure
``SLIC_ERROR_ROUTINE_<n>``, so check them with
``--bp-query=SLIC_ERROR_ROUTINE_<n>:SLIC_ERROR``. For all options, see
:doc:`../tools/dataflow/index` (``lotus-dfa-npa``) and
``tools/verifier/boolean-program/README.md``.

``lotus-bool-parse`` and ``lotus-bool-normalize``
(``-DLOTUS_ENABLE_BOOLEAN_PROGRAM_TOOLS=ON``) only prepare input for the
``lotus-demand-apa`` experiments. They do not verify programs.

Scope and usage
---------------

This frontend is intended for experiments that begin with predicate-program
input rather than LLVM IR.  Its lowering produces the relations and control
flow consumed by NPA; it is not a general parser for C, C++, or arbitrary
Boogie.  Treat the input language and lowering behavior as internal while the
component remains experimental, and use the unit test as the most reliable
executable example.
