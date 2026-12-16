"""Deterministic SMT-LIB bag cases. No external solver is used for generation."""
from collections import Counter
from random import Random

OPS = ("union_disjoint", "union_max", "inter_min", "difference_subtract",
       "difference_remove")
SORTS = ("Int", "String", "Real", "(_ BitVec 8)")


def integer(n):
    return str(n) if n >= 0 else f"(- {-n})"


def key(n, sort):
    if sort == "Int":
        return integer(n)
    if sort == "Real":
        return f"{n}.5" if n >= 0 else f"(- {-n}.5)"
    if sort == "String":
        return f'"key {n}"'
    if sort == "Bool":
        return str(bool(n)).lower()
    return f"(_ bv{n % 256} 8)"


def union(rows, sort="Int"):
    if not rows:
        return f"(as bag.empty (Bag {sort}))"
    if len(rows) == 1:
        return rows[0]
    return "(bag.union_disjoint " + " ".join(rows) + ")"


def literal(rows, sort="Int"):
    return union([f"(bag {key(x, sort)} {integer(n)})" for x, n in rows], sort)


def sample(r, sort="Int"):
    # Keep duplicates and nonpositive constructor counts in the input.
    rows = [(r.randrange(2) if sort == "Bool" else r.randint(-3, 4),
             r.choice([-3, 0, 1, 1, 2, 3, 5, 7, 11]))
            for _ in range(r.randint(2, 6))]
    bag = Counter()
    for x, n in rows:
        if n > 0:
            bag[x] += n
    return literal(rows, sort), bag


def apply(op, a, b):
    if op == "union_disjoint":
        return a + b
    if op == "union_max":
        return a | b
    if op == "inter_min":
        return a & b
    if op == "difference_subtract":
        return a - b
    return Counter({x: n for x, n in a.items() if x not in b})


def checked(r, predicate, setup=""):
    """Turn a known true predicate into a positive or negative test."""
    expected = r.choice(["sat", "unsat"])
    if expected == "unsat":
        predicate = f"(not {predicate})"
    return (f"(set-logic HO_ALL)\n{setup}(assert {predicate})\n(check-sat)\n",
            expected)


def ground(r):
    sort = r.choice(SORTS + ("Bool",))
    a, values = sample(r, sort)
    for _ in range(r.randint(1, 3)):
        op = r.choice(OPS)
        b, other = sample(r, sort)
        a = f"(bag.{op} {a} {b})"
        values = apply(op, values, other)
        if r.randrange(4) == 0:
            a = f"(bag.setof {a})"
            values = Counter(values.keys())
    return checked(r, f"(= {a} {literal(sorted(values.items()), sort)})")


def cardinality(r):
    sort = r.choice(SORTS)
    a, values = sample(r, sort)
    b, other = sample(r, sort)
    op = r.choice(OPS)
    result = apply(op, values, other)
    term = f"(bag.{op} {a} {b})"
    return checked(r, f"(and (= (bag.card {term}) {sum(result.values())}) "
                      f"(= (bag.card (bag.setof {term})) {len(result)}))")


def mapped(r):
    a, values = sample(r)
    k, m, d = r.randint(-4, 4), r.randint(1, 5), r.randint(-3, 3)
    pred = f"(lambda ((i Int)) (>= i {integer(k)}))"
    f = f"(lambda ((i Int)) (mod (+ i {integer(d)}) {m}))"
    result = Counter()
    for x, count in values.items():
        if x >= k:
            result[(x + d) % m] += count
    return checked(r, f"(= (bag.map {f} (bag.filter {pred} {a})) "
                      f"{literal(sorted(result.items()))})")


def folded(r):
    a, values = sample(r)
    init, scale = r.randint(-8, 8), r.randint(-5, 5)
    f = f"(lambda ((x Int) (s Int)) (+ s (* {integer(scale)} x)))"
    total = init + scale * sum(x * count for x, count in values.items())
    return checked(r, f"(= (bag.fold {f} {integer(init)} {a}) {integer(total)})")


def predicates(r):
    a, values = sample(r)
    k = r.randint(-4, 4)
    pred = f"(lambda ((x Int)) (< x {integer(k)}))"
    every = str(all(x < k for x in values)).lower()
    some = str(any(x < k for x in values)).lower()
    return checked(r, f"(and (= (bag.all {pred} {a}) {every}) "
                      f"(= (bag.some {pred} {a}) {some}))")


def nested(r):
    sort = r.choice(SORTS)
    a, left = sample(r, sort)
    b, right = sample(r, sort)
    if r.choice([True, False]):
        b, right = literal(list(reversed(left.items())), sort), left
    n, m = r.randint(1, 12), r.randint(1, 12)
    bag = f"(bag.union_disjoint (bag {a} {n}) (bag {b} {m}))"
    return checked(r, f"(= (bag.count {b} {bag}) {m + (n if left == right else 0)})")


def tables(r):
    rows = [(r.randrange(3), r.randrange(5), r.randint(1, 5))
            for _ in range(r.randint(2, 5))]
    table = union([f"(bag (tuple {x} {y}) {n})" for x, y, n in rows])
    index = r.randrange(2)
    counts = Counter()
    for row in rows:
        counts[row[index]] += row[2]
    op = r.choice(["project", "group", "join", "product"])
    if op == "group":
        test = f"(= (bag.card ((_ table.group {index}) {table})) {len(counts)})"
    elif op == "project":
        expected = union([f"(bag (tuple {x}) {n})" for x, n in counts.items()])
        test = f"(= ((_ table.project {index}) {table}) {expected})"
    else:
        u, v = r.randrange(5), r.randint(1, 7)
        other = f"(bag (tuple {u}) {v})"
        if op == "join":
            expr = f"((_ table.join {index} 0) {table} {other})"
            size = counts[u] * v
        else:
            expr = f"(table.product {table} {other})"
            size = sum(counts.values()) * v
        test = f"(= (bag.card {expr}) {size})"
    return checked(r, test)


def symbolic(r, family):
    sort = r.choice(SORTS)
    declarations = (f"(declare-const A (Bag {sort}))\n(declare-const B (Bag {sort}))\n"
                    f"(declare-const x {sort})\n(declare-const y {sort})\n"
                    "(declare-const n Int)\n")
    k, m = r.randint(1, 32), r.randint(1, 32)
    alias = r.choice(["=", "distinct"])
    leaves = ["A", "B", "(bag x n)", f"(bag y {k})",
              f"(bag {key(r.randint(-3, 3), sort)} {m})",
              f"(as bag.empty (Bag {sort}))"]

    def tree(depth):
        if not depth:
            return r.choice(leaves)
        if r.randrange(6) == 0:
            return f"(bag.setof {tree(depth - 1)})"
        return f"(bag.{r.choice(OPS)} {tree(depth - 1)} {tree(depth - 1)})"

    a, b = tree(2), tree(2)
    assumptions = (f"(assert ({alias} x y))\n"
                   f"(assert ({r.choice(['>=', '<=', '='])} n {integer(r.randint(-2, 5))}))\n")
    if family == "laws":
        op = r.choice(OPS[:3])
        lhs = f"(bag.{op} {a} {b})"
        rhs = f"(bag.{op} {b} {a})"
        return checked(r, f"(= {lhs} {rhs})", declarations)
    if family == "aliases":
        op = r.choice(OPS)
        count = apply(op, Counter({0: k}), Counter({int(alias != "="): m}))[0]
        return checked(r, f"(= (bag.count x (bag.{op} (bag x {k}) (bag y {m}))) {count})",
                       declarations + f"(assert ({alias} x y))\n")
    if family == "incremental":
        # The temporary assumption and the pushed assertion must both disappear.
        return (f"(set-logic ALL)\n(set-option :incremental true)\n{declarations}"
                f"(assert (= (bag.count x A) {k}))\n"
                f"(check-sat-assuming ((= (bag.count x A) {k + m})))\n"
                f"(push 1)\n(assert (= (bag.count y B) {r.randint(0, 500)}))\n"
                "(check-sat)\n(pop 1)\n(check-sat-assuming ((= (bag.count y B) 501)))\n",
                "unsat,sat,sat")
    if family == "counts":
        formula = f"({r.choice(['=', '<', '>='])} (bag.count x {a}) (bag.count y {b}))"
    else:
        formula = f"({r.choice(['=', 'distinct', 'bag.subbag'])} {a} {b})"
    return (f"(set-logic ALL)\n{declarations}{assumptions}"
            f"(assert (bag.member x A))\n(assert (= (bag.count y B) {m}))\n"
            f"(assert {formula})\n(check-sat)\n", None)


CONCRETE = (ground, cardinality, mapped, folded, predicates, nested, tables)
SYMBOLIC = ("laws", "aliases", "incremental", "counts", "relations")


def generate(count, seed):
    """Yield only unique inputs. Increasing count preserves the existing prefix."""
    r = Random(seed)
    seen = set()
    for i in range(count):
        slot = i % (len(CONCRETE) + len(SYMBOLIC))
        for _ in range(1000):
            if slot < len(CONCRETE):
                factory = CONCRETE[slot]
                name = factory.__name__
                script, expected = factory(r)
            else:
                name = SYMBOLIC[slot - len(CONCRETE)]
                script, expected = symbolic(r, name)
            if script not in seen:
                break
        else:
            raise ValueError(f"cannot generate more distinct {name} cases")
        seen.add(script)
        yield f"{name}-{i:06d}", script, expected
