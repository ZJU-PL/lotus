# Finite bags in Lotus

`LotusBags` implements multiplicity constraints on top of Z3. The
`lotus-solver-bags` frontend reads cvc5-style SMT-LIB from a file or stdin.
Neither target links or invokes cvc5.

```sh
cmake -S . -B build -DLOTUS_BUILD_TESTS=ON
cmake --build build --target lotus-solver-bags solvers_tests -j4
build/bin/lotus-solver-bags <<'SMT'
(set-logic ALL)
(set-option :produce-models true)
(declare-const x String)
(define-fun A () (Bag String)
  (bag.union_disjoint (bag "a" 2) (bag "b" 3)))
(assert (= 3 (bag.count x A)))
(check-sat)
(get-value (x (bag.card A)))
SMT
```

The answer is `sat`, with `x = "b"` and total cardinality 5. Use
`--tlimit-per=MS` to budget each check and `--max-support=N` to increase
the search beyond eight distinct keys per free bag.

## Calling the library

Link against `LotusBags` and include `Solvers/Bags/BagTheory.h`. The
callback must build the same constraints on each invocation. Create bag
variables with `variable`, never with an unrestricted Z3 array constant.
Use the optional model callback to inspect terms from the successful
invocation. For scripts, use `lotus::bags::runSmt2` in `BagSmt2.h`.

```cpp
z3::context context;
using namespace lotus::bags;
auto result = solve(context, [&](BagTheory &t) {
  auto a = t.variable(context.int_sort());
  auto b = t.variable(context.int_sort());
  auto x = context.int_const("x");
  t.solver.add(t.subbag(a, b));
  t.solver.add(t.count(x, a) > t.count(x, b));
}); // unsat
```

## Encoding and limits

A bag of elements of sort `T` is an array from `T` to nonnegative integers.
Z3 array equality supplies extensionality. Additive union sums counts; max
union and intersection take their maximum and minimum. Subtraction clamps
at zero, whereas removal deletes every copy of a key present on the right.
Nonpositive constructor counts give the empty bag.

* For model search, start with zero arrays and store symbolic keys and
  counts. Each free bag can use one, two, four, then eight keys by default.
  Multiplicities are unbounded integers. Cardinality counts keys once even
  when two expressions alias. Mapping sums counts when images collide.
  Explicit bags and derived terms can exceed the free-variable limit.
* For refutation, drop the support limit. Quantified pointwise equations
  constrain arrays, and necessary facts about cardinality, images and
  partitions constrain the remaining operations. For example, the sum of
  counts of observed distinct keys is a lower bound on total cardinality.
  Only an inconsistent relaxation or an exact encoding proves `unsat`.
  The unrestricted attempt has a 1.5 second Z3 budget. A failed bounded
  search without a refutation returns `unknown`.

The frontend supports core bag operations, `bag.choose`, `bag.setof`,
`bag.all`, `bag.some`, map, filter, fold, constant partitions, tuple and
nullable values, and table product, join, projection, grouping and
aggregation. It rebuilds each check from the active assertions, including
scopes and temporary assumptions. Model output covers declared constants;
unconstrained values, ordering and formatting can differ from cvc5.

This is not a drop-in cvc5 implementation. The parser implements a subset of
SMT-LIB; it does not support quantification over bags, arbitrary higher-order
terms, uninterpreted functions returning bags, proofs or cores. It accepts
solver tuning options from regression scripts without emulating their effects.
Use order-independent folds: iteration follows support order. For general
folds with symbolic or very large multiplicities the search also bounds
repetitions per key; additive folds have a direct arithmetic encoding.

## Testing

```sh
build/bin/tests/solvers_tests --gtest_filter='BagsTest.*'
python3 scripts/bags_difftest.py ~/Downloads/cvc5-main --timeout 60
```

The Python runner uses the checkout's `build/bin/cvc5` as a test oracle.
Override it with `--cvc5 PATH`. It compares status streams and expected
parse errors, not model text. It removes expected-status annotations before
running either solver, reports annotation disagreements separately, and
exits nonzero for mismatches or incomplete comparisons.

For a larger run, generate 7,200 unique SMT-LIB scripts (600 per family):

```sh
python3 -B scripts/bags_difftest.py ~/Downloads/cvc5-main \
  --generate 7200 --seed 42 --jobs 10 --timeout 5
```

The generator covers ground algebra, cardinality, map/filter, fold,
all/some predicates, nested bags, tables, algebraic laws, symbolic key
aliasing, incremental scopes, symbolic counts and bag relations.
Incremental scripts contain three checks each. The first ten families
also check an independent expectation from Python multiset arithmetic or
a known logical property. The last two compare the solvers directly.

The default report is `build/bags-difftest/seed-42/results.csv`. Each row
records one script, its optional expected answers and both status streams.
Timeouts, errors, unknown results and disagreements also produce a replayable
`.smt2` file and a `.log` with both outputs. To rerun one row, repeat the
command with the same seed and count, adding, for example,
`--filter '^ground-000000$' --results build/bags-replay`. Use a different
output directory to keep the original report.
