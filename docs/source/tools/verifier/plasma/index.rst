Plasma Tool
===========

This page documents the ``lotus-verify-plasma`` verifier front-end in ``tools/verifier/plasma/``.

**Binary**: ``lotus-verify-plasma``

**Source**: ``tools/verifier/plasma/lotus-verify-plasma.cpp``

Overview
--------

``lotus-verify-plasma`` analyzes a target function or block using the Plasma framework. It can
run in a lightweight reachability mode, a native abstract-domain mode, or a
SymAbs-backed SMT mode.

Basic usage
-----------

.. code-block:: bash

   ./build/bin/lotus-verify-plasma input.bc
   ./build/bin/lotus-verify-plasma input.bc --function=foo
   ./build/bin/lotus-verify-plasma input.bc --function=foo --block=loop.header
   ./build/bin/lotus-verify-plasma input.bc --symabs --abstract-domain=Octagon

Important options
-----------------

- ``--function=<name>`` selects the function to analyze. The default is
  ``main`` when available, otherwise the first defined function.
- ``--block=<label>`` analyzes to a named block instead of the function return.
- ``--abstract-domain=<name>`` selects a native domain (for example ``Interval``,
  ``Octagon``, ``Wrapped``, ``Congruence``, ``Gauge``, ``GaugeCongruence``, ``Eq``, or
  ``ExplicitValue``), or a SymAbsAI domain when ``--symabs`` is enabled.
- ``--symabs`` enables SMT-backed symbolic abstraction.
- ``--represent-all`` includes unnamed SSA values in the printed invariant.
- ``--widening-delay`` and ``--widening-frequency`` tune widening in SymAbs
  mode.
- ``--reachability`` only reports whether the target is reachable.
- ``--list-functions`` and ``--list-blocks`` inspect available analysis targets.
- ``--log-level=none|error|warning|info|progress|debug|trace`` controls
  diagnostic output.
- ``--interprocedural`` follows calls from the selected entry function. Use
  ``--entry=<name[,name...]>`` to select entries, and
  ``--interprocedural-recursive`` to compute recursive summaries.
- ``--max-call-cache=<N>`` bounds the number of cached functional summaries
  per callee (unbounded by default, auto-bounded on large modules).
- ``--context-diagnosis`` enables demand-driven post-analysis calling-context
  diagnosis on interprocedural warning and error sites.
- ``--check=<spec>`` runs property checks such as ``assert``, ``null``,
  ``bof``, ``uaf``, ``memsafety``, or ``all``. ``--error-locations`` checks
  module-wide error sites when interprocedural mode is enabled.
- ``--alias-analysis=<name>`` selects the region-memory backend; ``seadsa-ci``
  is the default.

See also
--------

- See :doc:`../../../verification/plasma` for the framework-level overview.
