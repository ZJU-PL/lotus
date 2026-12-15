Separation logic
================

Build the command-line solver with
``cmake --build build --target lotus-solver-sep``. It reads SMT-LIB from a
file or standard input. For example:

.. code-block:: console

   $ build/bin/lotus-solver-sep --sep-engine=convolution --produce-models example.smt2

.. code-block:: smtlib

   (set-logic QF_ALL)
   (declare-heap (Int Int))
   (declare-const x Int)
   (declare-const y Int)
   (assert (sep (pto x 10) (pto y 20)))
   (assert (wand (pto x 42) false))
   (check-sat)
   (get-model)

This is satisfiable: the heap already owns ``x``, so no disjoint extension
can contain the requested cell. Adding ``(assert (= x y))`` before the check
makes the separating conjunction impossible.

Engine selection
----------------

* ``--sep-engine=cegar`` (default): Z3 heap labels and counterexample-guided
  refinement. The options ``--sep-min-refine`` and ``--sep-pre-skolem-emp``
  belong to this path.
* ``--sep-engine=convolution``: use heap convolution for quantifier-free
  formulas, including arbitrary nesting of Boolean connectives, ``sep`` and
  ``wand``. Explicit quantifiers and unsupported spatial contexts return
  ``unknown``. There is no implicit switch to the other algorithm.
* ``--sep-engine=auto``: try convolution and retry the original problem with
  CEGAR on ``unknown``. Pure queries with no declared heap use Z3 directly.

Choose a convolution method explicitly. There is no density threshold
or automatic change of method, even with ``--sep-engine=auto``.

* ``--sep-convolution-method=dense`` (default) computes a truth table over
  the entire abstract heap space using ranked transforms.
* ``--sep-convolution-method=sparse`` computes unions of products of allowed
  digits and anonymous count intervals. It works well when a few such
  products describe the satisfying heaps or their complement.
* ``--sep-convolution-singleton`` (default on) keeps exact heaps such as
  ``emp``, points-to and their separating products as digit vectors.
  Joining two of them needs no table, even if the mixed-radix index
  would overflow. Dense star with one fixed operand and dense wand with
  a fixed antecedent use direct shifts. Use ``--no-sep-convolution-singleton``
  to measure either method without the shortcut.

.. code-block:: console

   $ build/bin/lotus-solver-sep --sep-engine=convolution --sep-convolution-method=sparse example.smt2
   $ build/bin/lotus-solver-sep --sep-engine=convolution --sep-convolution-method=dense --no-sep-convolution-singleton example.smt2

The same options work in SMT-LIB and through ``lotus::sep::Solver``,
``Z3SepSolver`` and the LIBSMT bridge. Set them before checking:

.. code-block:: smtlib

   (set-option :sep-engine convolution)
   (set-option :sep-convolution-method sparse)
   (set-option :sep-convolution-singleton true)
   (set-option :sep-convolution-max-states 65536)

.. code-block:: cpp

   solver.setOption("sep-engine", "convolution");
   solver.setOption("sep-convolution-method", "sparse");
   solver.setOption("sep-convolution-singleton", "true");
   solver.setOption("sep-convolution-max-states", "65536");
   solver.setOption("produce-models", "true");

The budget ranges from 1 to 1,048,576 (default 65,536). It limits states
per materialized dense table or boxes per intermediate sparse union.
It does not limit the implicit number of heaps covered by a sparse box.
The solver also limits anonymous counts to 4,096, shared table caching to
64 MiB, and background candidates to 4,096. Materializing a model with more
than 4,096 anonymous cells is unsupported. Exhausting a limit returns
``unknown``; use ``Result::getUnknownExplanation()`` for details.

How the convolution engine works
--------------------------------

Z3 solves the required pure conjuncts and proposes an interpretation.
Location terms are grouped by equality, excluding the distinguished nil
value. Each address has one digit: absent, a data value tested there, or
an untested value if the sort admits one. Thus repeated addresses share
both ownership and data. If no heap works, Lotus blocks the observed
pure truth values, nil tests, address partition and per-address data
equalities together, rather than excluding only concrete numerals.
On success it can ask Z3 for witnesses under the same observations.

Anonymous locations have no individually observable content. Let *k* be
one for an empty-heap or points-to test, zero for pure atoms, the maximum
of child bounds for Boolean operators, and their sum for spatial operators.
Only allocated and free anonymous counts up to *k* can be distinguished:
a split divides allocated cells, while an extension divides free cells.
When dividing a count above the sum of the child thresholds, one can
preserve all counts below their thresholds and assign the surplus to a
saturated part. This works in either direction. Consequently an infinite
domain uses saturating addition at *k*. A finite domain with *a* anonymous
slots uses a representative capacity of min(*a*, 2*k*), with ordinary
addition and no overflow. This preserves both nearly empty and nearly full
heaps. Uninterpreted sorts use the extensible-domain convention for
quantifier-free problems; Boolean and bit-vector sorts have fixed capacity.

For each named heap, the forward transform sums over its subheaps, grouped
by rank (number of allocated named addresses). Multiplying and inverting
these sums selects pairs with exactly that union. Retaining only the
union's rank excludes overlaps. With the left operand fixed, call this
integer linear map C. Star tests whether C applied to the right operand
is positive. Wand applies the transpose of C to the complement of the
right operand and tests for zero: every counted pair is a disjoint
extension violating the consequent. Only the arithmetic part of the
circuit is transposed.

With *r* named addresses, *b* anonymous count states and *N* total heap
states, a dense binary spatial operator takes O((r+1)² b N) arithmetic operations
and O((r+1) N) temporary words. This bound is per Z3 interpretation,
not for the full symbolic search. Counts use unsigned modular arithmetic:
a fixed heap has at most N violating extensions. A star result has at
most 2^r named splits and b(b+1)/2 anonymous splits. Since 2^r b ≤ N,
the final count fits in 32 bits at the hard limits N ≤ 2²⁰ and b ≤ 4097.
Intermediate unsigned wraparound preserves that final count.

Sparse negation toggles a complement flag. When positive boxes are
needed, subtraction splits a box along the first coordinate outside
the excluded region. Star enumerates compatible pairs of boxes and
computes their disjoint unions coordinate by coordinate. Wand pairs
the antecedent with the *complement* of the consequent, computes the
inverse images of these unions, and complements the resulting set of
counterexamples. For example, ``(sep (pto x 1) true)`` constrains only
the digit at x. All other digits remain free in one box. Pair products
cost O(p q D) for p and q explicit boxes and D the sum of named radices
plus one. Complement expansion and intermediate unions can still grow
exponentially.
