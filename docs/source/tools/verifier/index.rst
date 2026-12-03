Verifier Tools
==============

This page documents verification tools under ``tools/verifier/``. These tools
focus on program verification, abstract interpretation, and model checking.

CLAM – Numerical Abstract Interpretation
----------------------------------------

CLAM is a static analysis framework based on abstract interpretation over
numerical abstract domains. It is designed for inferring invariants and
checking safety properties over LLVM bitcode.

**Binaries**: ``clam``, ``clam-pp``, ``clam-diff``  
**Location**: ``tools/verifier/clam/``

**Quick Start**:

.. code-block:: bash

   # Analyze with interval domain
   ./build/bin/clam --crab-dom=int --crab-check program.bc

   # Preprocess bitcode
   ./build/bin/clam-pp program.bc -o prep.bc

   # Compare analysis results
   ./build/bin/clam-diff baseline.json modified.json

For detailed documentation, see :doc:`clam/index`.

SymAbsAI – Symbolic Abstraction + Abstract Interpretation
----------------------------------------------------------

SymAbsAI is a framework for static program analysis using symbolic abstraction
to provide a flexible interface for designing program analyses in a
compositional way.

**Binary**: ``lotus-verify-symabs-ai``
**Source**: ``tools/verifier/symabs-ai/lotus-verify-symabs-ai.cpp``

**Quick Start**:

.. code-block:: bash

   # Analyze the default function (main, or the first defined function)
   ./build/bin/lotus-verify-symabs-ai example.bc

   # Analyze specific function
   ./build/bin/lotus-verify-symabs-ai --function=foo example.bc

   # Follow calls from the selected entry function
   ./build/bin/lotus-verify-symabs-ai --interprocedural example.bc

For detailed documentation, see :doc:`symabs-ai/index`.

Plasma – Path-expression LLVM Abstract Static Machine
------------------------------------------------------

PLASMA is a multi-mode abstract interpretation and property-checking framework
supporting both fast native statement-wise domains (no SMT) and ``--symabs``
SMT-backed symbolic abstraction.

**Binary**: ``lotus-verify-plasma``
**Source**: ``tools/verifier/plasma/lotus-verify-plasma.cpp``

**Quick Start**:

.. code-block:: bash

   ./build/bin/lotus-verify-plasma program.bc --abstract-domain=Zone
   ./build/bin/lotus-verify-plasma program.bc --function=foo --block=loop.header --check=memsafety
   ./build/bin/lotus-verify-plasma program.bc --symabs --abstract-domain="Interval, Zones"

For detailed documentation, see :doc:`plasma/index`.

SeaHorn – Verification Framework
---------------------------------

SeaHorn is a large-scale SMT-based verification framework built on constrained
Horn clauses (CHC), symbolic execution, and abstraction-refinement.

**Binaries**: ``seahorn``, ``seapp``, ``seainspect``  
**Location**: ``tools/verifier/seahorn/``

**Quick Start**:

.. code-block:: bash

   # Bounded model checking
   ./build/bin/seahorn --horn-bmc program.bc

   # CHC-based verification
   ./build/bin/seahorn --horn-solve program.bc

For detailed documentation, see :doc:`seahorn/index`.

SMACK – LLVM-to-Boogie Verification
-----------------------------------

SMACK translates LLVM bitcode into Boogie programs for verifier backends. The
SMACK implementation lives under ``third-party/verification/smack/``
with the command-line frontend under ``tools/verifier/smack/``.

**Binaries**: ``llvm2bpl``, ``extern-statics``  
**Location**: ``tools/verifier/smack/``

``llvm2bpl`` is the LLVM-to-Boogie translator and ``extern-statics``
externalizes static functions; the ``smack`` frontend script and its helpers
(``smack-doctor``, ``smack-svcomp-wrapper.sh``) are installed alongside them.

**Build status**: built only when ``LOTUS_ENABLE_SMACK=ON``.

For detailed documentation, see :doc:`../../verification/smack`.

Mosaic – Theory-Modular CHC Solving
-----------------------------------

Mosaic is a theory-modular Constrained Horn Clause (CHC) solver that decomposes
proof obligations into mixed-theory sub-problems (Int/BV).

**Binary**: ``lotus-verify-mosaic``  
**Location**: ``tools/verifier/mosaic/``

**Quick Start**:

.. code-block:: bash

   ./build/bin/lotus-verify-mosaic input.smt2
   ./build/bin/lotus-verify-mosaic --backend=mosaic --force-preprocess input.smt2

For detailed documentation, see :doc:`../../verification/mosaic`.

Horn-ICE – CHC Verification with Learning
-----------------------------------------

Horn-ICE provides CHC (Constrained Horn Clause) verification with invariant
learning capabilities.

**Binaries**: ``chc_verifier``, ``hice-dt``  
**Location**: ``third-party/horn-ice/``

**Usage**:

.. code-block:: bash

   # CHC verification
   ./build/bin/chc_verifier input.smt2

   # CHC verification with learning
   ./build/bin/hice-dt input.smt2

**Build status**: built by default when ``LOTUS_ENABLE_HORN_ICE=ON``.

For detailed documentation, see :doc:`horn-ice/index`.

.. toctree::
   :maxdepth: 1

   clam/index
   plasma/index
   symabs-ai/index
   seahorn/index
   horn-ice/index
