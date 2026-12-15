#!/usr/bin/env python3
"""Differential test generator and runner comparing lotus-solver-sep against cvc5."""

import argparse
import concurrent.futures
import os
import random
import re
import shlex
import subprocess
import sys
import time
from collections import Counter, defaultdict
from pathlib import Path
from typing import Dict, List, Optional, Tuple

DEFAULT_CVC5 = "/Users/rainoftime/Downloads/cvc5-main/build/bin/cvc5"
DEFAULT_LOTUS = "/Users/rainoftime/Work/analysis/lotus/build/bin/lotus-solver-sep"
DEFAULT_CORPUS_DIR = (
    "/Users/rainoftime/.gemini/antigravity-cli/brain/"
    "ef0c3ce3-f0be-4f9a-8eb2-e348542e5433/scratch/sep_difftest_corpus"
)

SAFE_LOTUS_FLAGS = {
    "--produce-models",
    "--sep",
    "--no-sep",
    "--sep-min-refine",
    "--sep-pre-skolem-emp",
    "--incremental",
    "--learned-rewrite",
    "--finite-model-find",
    "--quant-epr",
    "--full-saturate-quant",
}


class InstanceGenerator:
    """Generates diverse SL(T)_{Loc, Data} SMT-LIB 2.6 benchmarks."""

    def __init__(self, rng: random.Random) -> None:
        self.rng = rng

    def _loc_vars(self, prefix: str = "l", count: int = 4) -> List[str]:
        return [f"{prefix}{i}" for i in range(count)]

    def _val_vars(self, prefix: str = "v", count: int = 4) -> List[str]:
        return [f"{prefix}{i}" for i in range(count)]

    def _int_atom(self, vs: List[str]) -> str:
        c = self.rng.randint(0, 6)
        choice = self.rng.randint(0, 5)
        if choice == 0:
            return str(self.rng.randint(-3, 8))
        if choice == 1:
            return self.rng.choice(vs)
        if choice == 2:
            return f"(+ {self.rng.choice(vs)} {self.rng.randint(-2, 4)})"
        if choice == 3:
            return f"(- {self.rng.choice(vs)} {self.rng.randint(1, 3)})"
        if choice == 4:
            return f"(+ {self.rng.choice(vs)} {self.rng.choice(vs)})"
        return f"(ite (= {self.rng.choice(vs)} {c}) {self.rng.randint(0, 3)} {self.rng.choice(vs)})"

    def _int_pure(self, locs: List[str], vals: List[str], nil_t: str) -> str:
        all_v = locs + vals
        op = self.rng.choice(["=", "distinct", "<", "<=", ">", ">=", "non_nil", "mod_eq"])
        a = self._int_atom(all_v)
        b = self._int_atom(all_v)
        if op == "=":
            return f"(= {a} {b})"
        if op == "distinct":
            x, y = self.rng.sample(all_v, 2)
            return f"(distinct {x} {y})"
        if op in ("<", "<=", ">", ">="):
            return f"({op} {a} {b})"
        if op == "non_nil":
            return f"(not (= {self.rng.choice(locs)} {nil_t}))"
        x = self.rng.choice(all_v)
        m = self.rng.choice([2, 3, 4])
        r = self.rng.randint(0, m - 1)
        return f"(= (mod {x} {m}) {r})"

    def _bv_atom(self, vs: List[str], w: int) -> str:
        mask = (1 << w) - 1
        c = self.rng.randint(0, mask)
        choice = self.rng.randint(0, 5)
        if choice == 0:
            return f"(_ bv{c} {w})"
        if choice == 1:
            return self.rng.choice(vs)
        if choice == 2:
            return f"(bvadd {self.rng.choice(vs)} (_ bv{self.rng.randint(0, min(mask, 5))} {w}))"
        if choice == 3:
            return f"(bvsub {self.rng.choice(vs)} {self.rng.choice(vs)})"
        if choice == 4:
            return f"(bvand {self.rng.choice(vs)} (_ bv{c} {w}))"
        return f"(bvor {self.rng.choice(vs)} (_ bv{self.rng.randint(1, mask)} {w}))"

    def _bv_pure(self, locs: List[str], vals: List[str], w: int, nil_t: str) -> str:
        all_v = locs + vals
        op = self.rng.choice(["=", "bvult", "bvule", "bvslt", "distinct", "non_nil"])
        a = self._bv_atom(all_v, w)
        b = self._bv_atom(all_v, w)
        if op == "non_nil":
            return f"(not (= {self.rng.choice(locs)} {nil_t}))"
        if op == "distinct":
            x, y = self.rng.sample(all_v, 2)
            return f"(distinct {x} {y})"
        return f"({op} {a} {b})"

    def _gen_spatial(
        self,
        depth: int,
        max_depth: int,
        gen_loc,
        gen_data,
        gen_pure,
        allow_wand: bool = True,
        allow_pure_in_star: bool = True,
    ) -> str:
        if depth >= max_depth:
            pick = self.rng.random()
            if pick < 0.20:
                return "sep.emp"
            if pick < 0.85:
                return f"(pto {gen_loc()} {gen_data()})"
            return f"(not (pto {gen_loc()} {gen_data()}))"

        kinds = ["emp", "pto", "sep2", "sep3", "not", "and", "or", "implies", "ite"]
        if allow_wand:
            kinds.append("wand")
        if allow_pure_in_star:
            kinds.append("pure")

        weights = {
            "emp": 1,
            "pto": 4,
            "sep2": 4,
            "sep3": 2,
            "not": 3,
            "and": 2,
            "or": 2,
            "implies": 1,
            "ite": 1,
            "wand": 2,
            "pure": 2,
        }
        k = self.rng.choices(kinds, weights=[weights[x] for x in kinds], k=1)[0]

        sub = lambda d_inc=1, w=allow_wand: self._gen_spatial(
            depth + d_inc, max_depth, gen_loc, gen_data, gen_pure, w, allow_pure_in_star
        )

        if k == "emp":
            return "sep.emp"
        if k == "pto":
            return f"(pto {gen_loc()} {gen_data()})"
        if k == "pure":
            return gen_pure() if self.rng.random() < 0.8 else "true"
        if k == "sep2":
            return f"(sep {sub()} {sub()})"
        if k == "sep3":
            return f"(sep {sub()} {sub()} {sub()})"
        if k == "not":
            return f"(not {sub()})"
        if k == "and":
            return f"(and {sub()} {sub()})"
        if k == "or":
            return f"(or {sub()} {sub()})"
        if k == "implies":
            return f"(=> {sub()} {sub()})"
        if k == "ite":
            return f"(ite {gen_pure()} {sub()} {sub()})"
        # Note: use explicit non-nil awareness when negative wands might hit cvc5's instantiateLabel quirk
        return f"(wand {sub(1, False)} {sub(1, False)})"

    def gen_int_heap_arith(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("x", 4)
        vals = self._val_vars("a", 4)
        nil_t = "(as sep.nil Int)"
        lines = ["(set-logic QF_ALL)", "(declare-heap (Int Int))"]
        for v in locs + vals:
            lines.append(f"(declare-const {v} Int)")
        if self.rng.random() < 0.5:
            lines.append(f"(assert (= {nil_t} {self.rng.choice([0, -1])}))")

        gen_loc = lambda: self._int_atom(locs)
        gen_data = lambda: self._int_atom(vals)
        gen_pure = lambda: self._int_pure(locs, vals, nil_t)

        max_d = 3 if self.rng.random() < 0.25 else 2
        n_spatial = self.rng.randint(1, 3)
        for _ in range(n_spatial):
            lines.append(f"(assert {self._gen_spatial(0, max_d, gen_loc, gen_data, gen_pure)})")
        n_pure = self.rng.randint(1, 3)
        for _ in range(n_pure):
            lines.append(f"(assert {gen_pure()})")
        lines.append("(check-sat)")
        return "int_heap_arith", "\n".join(lines) + "\n"

    def gen_bv_heap(self, idx: int) -> Tuple[str, str]:
        w = self.rng.choice([2, 4, 8, 32])
        locs = self._loc_vars("p", 3)
        vals = self._val_vars("d", 3)
        sort = f"(_ BitVec {w})"
        nil_t = f"(as sep.nil {sort})"
        lines = ["(set-logic QF_ALL)", f"(declare-heap ({sort} {sort}))"]
        for v in locs + vals:
            lines.append(f"(declare-const {v} {sort})")
        if self.rng.random() < 0.6:
            lines.append(f"(assert (= {nil_t} (_ bv0 {w})))")

        def gen_bv_expr(vs: List[str]) -> str:
            if w >= 4 and self.rng.random() < 0.2:
                half = w // 2
                return f"(concat ((_ extract {w - 1} {half}) {self.rng.choice(vs)}) ((_ extract {half - 1} 0) {self.rng.choice(vs)}))"
            return self._bv_atom(vs, w)

        gen_loc = lambda: gen_bv_expr(locs)
        gen_data = lambda: gen_bv_expr(vals)
        gen_pure = lambda: self._bv_pure(locs, vals, w, nil_t)

        for _ in range(self.rng.randint(1, 2)):
            lines.append(f"(assert {self._gen_spatial(0, 2, gen_loc, gen_data, gen_pure)})")
        if self.rng.random() < 0.4 and w >= 4:
            # Mix ubv_to_int (SMT-LIB 2.7 / cvc5 1.5) + Int arithmetic constraint
            p = self.rng.choice(locs)
            lines.append(f"(assert (>= (ubv_to_int {p}) {self.rng.randint(0, 3)}))")
        else:
            lines.append(f"(assert {gen_pure()})")
        lines.append("(check-sat)")
        return f"bv{w}_heap", "\n".join(lines) + "\n"

    def gen_bool_heap(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("b", 3)
        vals = self._val_vars("v", 3)
        nil_t = "(as sep.nil Bool)"
        lines = ["(set-logic QF_ALL)", "(declare-heap (Bool Bool))"]
        for v in locs + vals:
            lines.append(f"(declare-const {v} Bool)")
        gen_loc = lambda: self.rng.choice(locs + ["true", "false"])
        gen_data = lambda: self.rng.choice(vals + ["true", "false", f"(not {self.rng.choice(vals)})"])
        gen_pure = lambda: self.rng.choice(
            [
                f"(= {self.rng.choice(locs)} {self.rng.choice(['true', 'false', nil_t])})",
                f"(not (= {self.rng.choice(locs)} {nil_t}))",
                f"(xor {self.rng.choice(vals)} {self.rng.choice(vals)})",
            ]
        )
        for _ in range(self.rng.randint(1, 3)):
            lines.append(f"(assert {self._gen_spatial(0, 2, gen_loc, gen_data, gen_pure)})")
        lines.append("(check-sat)")
        return "bool_heap", "\n".join(lines) + "\n"

    def gen_uninterp_heap(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("u", 4)
        vals = self._val_vars("w", 3)
        data_is_int = self.rng.random() < 0.5
        data_sort = "Int" if data_is_int else "U"
        nil_t = "(as sep.nil U)"
        lines = [
            "(set-logic QF_ALL)",
            "(declare-sort U 0)",
            f"(declare-heap (U {data_sort}))",
            "(declare-fun next (U) U)",
        ]
        for v in locs:
            lines.append(f"(declare-const {v} U)")
        for v in vals:
            lines.append(f"(declare-const {v} {data_sort})")

        gen_loc = lambda: self.rng.choice(locs + [f"(next {self.rng.choice(locs)})"])
        if data_is_int:
            gen_data = lambda: self._int_atom(vals)
            gen_pure = lambda: self.rng.choice(
                [
                    f"(= {self.rng.choice(locs)} {self.rng.choice(locs + [nil_t])})",
                    f"(not (= {self.rng.choice(locs)} {nil_t}))",
                    f"(< {self._int_atom(vals)} {self._int_atom(vals)})",
                ]
            )
        else:
            gen_data = lambda: self.rng.choice(vals + locs)
            gen_pure = lambda: self.rng.choice(
                [
                    f"(= {self.rng.choice(locs)} {self.rng.choice(locs + [nil_t])})",
                    f"(distinct {locs[0]} {locs[1]} {nil_t})",
                ]
            )

        for _ in range(self.rng.randint(1, 3)):
            lines.append(f"(assert {self._gen_spatial(0, 2, gen_loc, gen_data, gen_pure)})")
        lines.append(f"(assert {gen_pure()})")
        lines.append("(check-sat)")
        return "uninterp_heap", "\n".join(lines) + "\n"

    def gen_datatype_heap(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("p", 3)
        ints = self._val_vars("k", 3)
        nil_t = "(as sep.nil Loc)"
        two_ctor = self.rng.random() < 0.4
        if two_ctor:
            dt_decl = "(declare-datatypes ((Node 0)) (((leaf (lval Int)) (node (key Int) (next Loc)))))"
        else:
            dt_decl = "(declare-datatypes ((Node 0)) (((node (key Int) (next Loc)))))"
        lines = [
            "(set-logic QF_ALL)",
            "(declare-sort Loc 0)",
            dt_decl,
            "(declare-heap (Loc Node))",
        ]
        for v in locs:
            lines.append(f"(declare-const {v} Loc)")
        for v in ints:
            lines.append(f"(declare-const {v} Int)")
        lines.append("(declare-const n0 Node)")

        def gen_node() -> str:
            if self.rng.random() < 0.25:
                return "n0"
            if two_ctor and self.rng.random() < 0.4:
                return f"(leaf {self._int_atom(ints)})"
            return f"(node {self._int_atom(ints)} {self.rng.choice(locs + [nil_t])})"

        gen_loc = lambda: self.rng.choice(locs)
        pure_choices = [
            f"(= {self.rng.choice(locs)} {nil_t})",
            f"(not (= {self.rng.choice(locs)} {nil_t}))",
        ]
        if two_ctor:
            pure_choices.append(f"((_ is leaf) n0)")
            pure_choices.append(f"(=> ((_ is node) n0) (<= (key n0) {self._int_atom(ints)}))")
        else:
            pure_choices.append(f"(<= (key n0) {self._int_atom(ints)})")
            pure_choices.append(f"(= (next n0) {nil_t})")
        gen_pure = lambda: self.rng.choice(pure_choices)

        for _ in range(self.rng.randint(1, 2)):
            lines.append(f"(assert {self._gen_spatial(0, 2, gen_loc, gen_node, gen_pure)})")
        lines.append(f"(assert {gen_pure()})")
        lines.append("(check-sat)")
        return "datatype_heap", "\n".join(lines) + "\n"

    def gen_real_heap(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("x", 3)
        reals = self._val_vars("r", 3)
        nil_t = "(as sep.nil Int)"
        lines = ["(set-logic QF_ALL)", "(declare-heap (Int Real))"]
        for v in locs:
            lines.append(f"(declare-const {v} Int)")
        for v in reals:
            lines.append(f"(declare-const {v} Real)")

        gen_loc = lambda: self._int_atom(locs)
        gen_data = lambda: self.rng.choice(
            reals
            + [
                f"(+ {self.rng.choice(reals)} (to_real {self.rng.randint(1, 4)}))",
                f"(/ {self.rng.choice(reals)} 2.0)",
            ]
        )
        gen_pure = lambda: self.rng.choice(
            [
                f"(< {self.rng.choice(reals)} (+ {self.rng.choice(reals)} 1.5))",
                f"(>= {self.rng.choice(reals)} (to_real {self.rng.choice(locs)}))",
                f"(not (= {self.rng.choice(locs)} {nil_t}))",
            ]
        )
        for _ in range(self.rng.randint(1, 2)):
            lines.append(f"(assert {self._gen_spatial(0, 2, gen_loc, gen_data, gen_pure)})")
        lines.append(f"(assert {gen_pure()})")
        lines.append("(check-sat)")
        return "real_heap", "\n".join(lines) + "\n"

    def gen_array_set_combo(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("x", 3)
        vals = self._val_vars("a", 3)
        nil_t = "(as sep.nil Int)"
        lines = [
            "(set-logic QF_ALL)",
            "(declare-heap (Int Int))",
            "(declare-const arr (Array Int Int))",
            "(declare-const s (Set Int))",
        ]
        for v in locs + vals:
            lines.append(f"(declare-const {v} Int)")
        lines.append(f"(assert (set.member {locs[0]} (set.union s (set.singleton {locs[1]}))))")
        lines.append(f"(assert (= (select (store arr {locs[0]} {vals[0]}) {locs[0]}) {vals[0]}))")

        gen_loc = lambda: self.rng.choice(locs)
        gen_data = lambda: self.rng.choice(vals + [f"(select arr {self.rng.choice(locs)})"])
        gen_pure = lambda: self.rng.choice(
            [
                f"(set.member {self.rng.choice(locs)} s)",
                f"(= {self.rng.choice(vals)} (select arr {self.rng.choice(locs)}))",
                f"(not (= {self.rng.choice(locs)} {nil_t}))",
            ]
        )
        lines.append(f"(assert {self._gen_spatial(0, 2, gen_loc, gen_data, gen_pure)})")
        lines.append("(check-sat)")
        return "array_set_combo", "\n".join(lines) + "\n"

    def gen_define_fun_let_stress(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("x", 3)
        vals = self._val_vars("a", 3)
        nil_t = "(as sep.nil Int)"
        lines = [
            "(set-logic QF_ALL)",
            "(declare-heap (Int Int))",
            "(define-fun cell-or-emp ((p Int) (v Int)) Bool (or (and sep.emp (= p (as sep.nil Int))) (pto p v)))",
            "(define-fun pair-seg ((p Int) (q Int) (u Int) (v Int)) Bool (sep (pto p u) (pto q v)))",
        ]
        for v in locs + vals:
            lines.append(f"(declare-const {v} Int)")
        mode = self.rng.randint(0, 2)
        if mode == 0:
            lines.append(f"(assert (cell-or-emp {locs[0]} {vals[0]}))")
            lines.append(
                f"(assert (let ((z (+ {vals[0]} 1))) (not (pair-seg {locs[0]} {locs[1]} {vals[0]} z))))"
            )
            lines.append(f"(assert (not (= {locs[0]} {nil_t})))")
        elif mode == 1:
            lines.append(f"(assert (pair-seg {locs[0]} {locs[1]} {vals[0]} (+ {vals[0]} 2)))")
            lines.append(
                f"(assert (let ((k (+ {vals[0]} 2))) (or (not (pto {locs[0]} {vals[0]})) (= {locs[1]} {nil_t}) (> k 0))))"
            )
            lines.append(f"(assert (not (= {locs[0]} {nil_t})))")
        else:
            # Induce sat/unsat around shared aliases & let bindings
            lines.append(f"(assert (pair-seg {locs[0]} {locs[1]} {vals[0]} {vals[1]}))")
            if self.rng.random() < 0.6:
                lines.append(f"(assert (= {locs[0]} {locs[1]}))")
            lines.append(f"(assert (let ((w (+ {vals[0]} 1))) (=> (= {locs[1]} {locs[2]}) (not (sep sep.emp (pto {locs[2]} w))))))")
        lines.append("(check-sat)")
        return "define_fun_let", "\n".join(lines) + "\n"

    def gen_bool_spatial_connectives(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("x", 3)
        vals = self._val_vars("a", 3)
        nil_t = "(as sep.nil Int)"
        lines = ["(set-logic QF_ALL)", "(declare-heap (Int Int))"]
        for v in locs + vals:
            lines.append(f"(declare-const {v} Int)")
        p1 = f"(pto {self._int_atom(locs)} {self._int_atom(vals)})"
        p2 = f"(pto {self._int_atom(locs)} {self._int_atom(vals)})"
        s1 = f"(sep {p1} {p2})"
        c = self.rng.randint(0, 3)
        if c == 0:
            lines.append(f"(assert (= {p1} (not sep.emp)))")
        elif c == 1:
            lines.append(f"(assert (xor {s1} sep.emp))")
        elif c == 2:
            lines.append(f"(assert (ite {p1} (not (pto {locs[0]} {vals[0]})) (wand sep.emp {p2})))")
        else:
            lines.append(f"(assert (distinct {p1} {p2} sep.emp))")
        if self.rng.random() < 0.5:
            lines.append(f"(assert (not (= {locs[0]} {nil_t})))")
        lines.append("(check-sat)")
        return "bool_spatial_conn", "\n".join(lines) + "\n"

    def gen_nested_neg_wand_stress(self, idx: int) -> Tuple[str, str]:
        locs = self._loc_vars("x", 4)
        vals = self._val_vars("v", 4)
        nil_t = "(as sep.nil Int)"
        lines = ["(set-logic QF_ALL)", "(declare-heap (Int Int))"]
        for v in locs + vals:
            lines.append(f"(declare-const {v} Int)")
        lines.append(f"(assert (= {nil_t} 0))")
        # Constrain pointers non-nil to avoid cvc5's instantiateLabel t != nil omission on neg wand
        for p in locs:
            if self.rng.random() < 0.7:
                lines.append(f"(assert (not (= {p} {nil_t})))")

        gen_loc = lambda: self.rng.choice(locs)
        gen_data = lambda: self.rng.choice(vals)
        gen_pure = lambda: f"(= {self.rng.choice(vals)} {self.rng.choice(vals)})"

        patterns = [
            # Nested negated star inside positive/negative combinations
            f"(sep (pto {locs[0]} {vals[0]}) (pto {locs[1]} {vals[1]}))",
            f"(not (sep (pto {locs[0]} {vals[0]}) (not (sep (pto {locs[1]} {vals[1]}) sep.emp))))",
            f"(wand (pto {locs[0]} {vals[0]}) (sep (pto {locs[0]} {vals[0]}) (pto {locs[1]} {vals[1]})))",
            f"(and (wand (pto {locs[0]} {vals[0]}) (pto {locs[1]} {vals[1]})) (pto {locs[0]} {vals[0]}))",
            f"(not (wand (pto {locs[0]} {vals[0]}) (not sep.emp)))",
            f"(and (not (sep (pto {locs[0]} {vals[0]}) true)) (pto {locs[0]} {vals[0]}))",
            f"(wand (sep (pto {locs[0]} {vals[0]}) (pto {locs[1]} {vals[1]})) (pto {locs[2]} {vals[2]}))",
        ]
        for pat in self.rng.sample(patterns, k=self.rng.randint(2, 3)):
            if self.rng.random() < 0.35:
                lines.append(f"(assert (not {pat}))")
            else:
                lines.append(f"(assert {pat})")
        if self.rng.random() < 0.4:
            lines.append(f"(assert {self._gen_spatial(0, 2, gen_loc, gen_data, gen_pure)})")
        lines.append("(check-sat)")
        return "nested_neg_wand", "\n".join(lines) + "\n"

    def gen_quantified(self, idx: int) -> Tuple[str, str]:
        use_int = self.rng.random() < 0.65
        sort = "Int" if use_int else "U"
        nil_t = f"(as sep.nil {sort})"
        lines = ["(set-logic ALL)"]
        if not use_int:
            lines.append("(declare-sort U 0)")
        lines.append(f"(declare-heap ({sort} {sort}))")
        lines.append(f"(declare-const x {sort})")
        lines.append(f"(declare-const y {sort})")
        variant = self.rng.randint(0, 5)
        if variant == 0:
            lines.append(f"(assert (forall ((z {sort})) (not (pto z z))))")
            lines.append(f"(assert (or sep.emp (pto x x)))")
        elif variant == 1:
            lines.append(f"(assert (not sep.emp))")
            lines.append(f"(assert (forall ((a {sort}) (b {sort})) (=> (pto a b) (= a x))))")
        elif variant == 2:
            lines.append(
                f"(assert (wand (pto x y) (exists ((z {sort})) (sep (pto x y) (pto z z)))))"
            )
            lines.append(f"(assert (not (= x {nil_t})))")
        elif variant == 3:
            lines.append(f"(assert (exists ((z {sort})) (sep (pto x y) (pto z x))))")
            lines.append(f"(assert (= x y))")
        elif variant == 4:
            lines.append(f"(assert (forall ((z {sort})) (not (pto z y))))")
            lines.append(f"(assert (pto x y))")
        else:
            lines.append(f"(assert (exists ((z {sort})) (and (pto z y) (= z {nil_t}))))")
        lines.append("(check-sat)")
        return "quantified_sl", "\n".join(lines) + "\n"

    def generate(self, count: int, out_dir: Path, clean: bool = True) -> List[Tuple[str, Path, List[str]]]:
        out_dir.mkdir(parents=True, exist_ok=True)
        if clean:
            for old in out_dir.glob("*.smt2"):
                old.unlink()
        generators = [
            (self.gen_int_heap_arith, 20),
            (self.gen_bv_heap, 15),
            (self.gen_bool_heap, 8),
            (self.gen_uninterp_heap, 11),
            (self.gen_datatype_heap, 10),
            (self.gen_real_heap, 7),
            (self.gen_array_set_combo, 6),
            (self.gen_define_fun_let_stress, 6),
            (self.gen_bool_spatial_connectives, 5),
            (self.gen_nested_neg_wand_stress, 8),
            (self.gen_quantified, 4),
        ]
        funcs = [g[0] for g in generators]
        weights = [g[1] for g in generators]

        items: List[Tuple[str, Path, List[str]]] = []
        for i in range(count):
            fn = self.rng.choices(funcs, weights=weights, k=1)[0]
            family, script = fn(i)
            fpath = out_dir / f"{i:05d}_{family}.smt2"
            fpath.write_text(script, encoding="utf-8")
            extra_flags: List[str] = []
            if family in ("nested_neg_wand", "int_heap_arith") and self.rng.random() < 0.2:
                extra_flags.append("--sep-pre-skolem-emp")
            if family in ("nested_neg_wand", "bool_spatial_conn") and self.rng.random() < 0.15:
                extra_flags.append("--sep-min-refine")
            items.append((family, fpath, extra_flags))
        return items


def parse_status(rc: int, stdout: str, stderr: str) -> str:
    combined = (stdout + "\n" + stderr).strip()
    lines = [ln.strip() for ln in stdout.splitlines() if ln.strip()]
    for ln in lines:
        if ln in ("sat", "unsat", "unknown"):
            return ln
    if rc != 0:
        return f"ERR(rc={rc}): {combined[:160]}"
    return f"OTHER: {combined[:160]}"


def run_solver(
    binary: str, flags: List[str], smt2_path: Path, timeout: float
) -> Tuple[str, float, str]:
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            [binary, *flags, str(smt2_path)],
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        dt = time.monotonic() - t0
        st = parse_status(proc.returncode, proc.stdout, proc.stderr)
        return st, dt, proc.stdout
    except subprocess.TimeoutExpired:
        return "timeout", time.monotonic() - t0, ""


def extract_model_verification_script(
    orig_smt2: str, model_stdout: str
) -> Optional[str]:
    """Builds a cvc5 verification check asserting Lotus's reported model + heap."""
    if "(heap" not in model_stdout or "@" in model_stdout:
        # Abstract @U_i uninterpreted model values require sort domain mapping; skip.
        return None
    if "(define-datatypes" in orig_smt2 or "(declare-datatypes" in orig_smt2:
        return None
    if "(declare-sort" in orig_smt2:
        return None

    m_defines = re.findall(r"\(define-fun\s+\S+\s+\(\)\s+[^\n]+\)", model_stdout)
    heap_idx = model_stdout.find("(heap\n")
    if heap_idx < 0:
        return None
    heap_block = model_stdout[heap_idx:]
    # Lines inside (heap ... ) are heap_formula then nil_eq
    inner_lines = [ln.strip() for ln in heap_block.splitlines()[1:] if ln.strip()]
    # Drop final ')'
    if inner_lines and inner_lines[-1] == ")":
        inner_lines = inner_lines[:-1]
    if len(inner_lines) < 2:
        return None
    heap_term = " ".join(inner_lines[:-1])
    nil_eq = inner_lines[-1]

    # Build check script without (get-model) / (exit)
    base_lines = [
        ln
        for ln in orig_smt2.splitlines()
        if not ln.strip().startswith("(check-sat")
        and not ln.strip().startswith("(get-model")
        and not ln.strip().startswith("(exit")
    ]
    for d in m_defines:
        # Convert (define-fun name () Sort val) -> (assert (= name val))
        m = re.match(r"^\(define-fun\s+(\S+)\s+\(\)\s+(.+)\)$", d.strip())
        if not m:
            continue
        name, rest = m.group(1), m.group(2).strip()
        # Extract trailing value S-expr
        val = extract_last_sexpr(rest)
        if val is not None:
            base_lines.append(f"(assert (= {name} {val}))")
    base_lines.append(f"(assert {heap_term})")
    base_lines.append(f"(assert {nil_eq})")
    base_lines.append("(check-sat)")
    return "\n".join(base_lines) + "\n"


def extract_last_sexpr(text: str) -> Optional[str]:
    s = text.strip()
    if not s:
        return None
    if s.endswith(")"):
        depth = 0
        for idx in range(len(s) - 1, -1, -1):
            if s[idx] == ")":
                depth += 1
            elif s[idx] == "(":
                depth -= 1
                if depth == 0:
                    return s[idx:]
        return None
    parts = s.split()
    return parts[-1] if parts else None


def collect_cvc5_regressions(dirs: List[str]) -> List[Tuple[str, Path, List[str]]]:
    items: List[Tuple[str, Path, List[str]]] = []
    for d in dirs:
        p = Path(d)
        if not p.is_dir():
            continue
        for f in sorted(p.glob("*.smt2")):
            cmd_flags: List[str] = []
            text = f.read_text(encoding="utf-8", errors="ignore")
            for ln in text.splitlines():
                if ln.startswith("; COMMAND-LINE:"):
                    raw = ln.split(":", 1)[1].strip()
                    cmd_flags = [tok for tok in shlex.split(raw) if tok in SAFE_LOTUS_FLAGS]
                    break
            items.append((f"cvc5_{p.parent.name}_{p.name}", f, cmd_flags))
    return items


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cvc5", default=DEFAULT_CVC5)
    ap.add_argument("--lotus", default=DEFAULT_LOTUS)
    ap.add_argument("--corpus-dir", default=DEFAULT_CORPUS_DIR)
    ap.add_argument("--count", type=int, default=600)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--timeout", type=float, default=5.0)
    ap.add_argument("--workers", type=int, default=8)
    ap.add_argument("--verify-models", action="store_true")
    ap.add_argument("--regressions", nargs="*", default=[])
    args = ap.parse_args()

    items: List[Tuple[str, Path, List[str]]] = []
    if args.regressions:
        items.extend(collect_cvc5_regressions(args.regressions))
    if args.count > 0:
        gen = InstanceGenerator(random.Random(args.seed))
        items.extend(gen.generate(args.count, Path(args.corpus_dir)))

    if not items:
        print("No test instances to run.")
        return 1

    print(
        f"Running differential test on {len(items)} instances "
        f"(workers={args.workers}, timeout={args.timeout}s, verify_models={args.verify_models})..."
    )

    counts: Counter = Counter()
    by_family: Dict[str, Counter] = defaultdict(Counter)
    mismatches: List[Tuple[str, Path, List[str], str, str]] = []
    model_failures: List[Tuple[str, Path, str, str]] = []
    lotus_time = 0.0
    cvc5_time = 0.0

    def test_one(item: Tuple[str, Path, List[str]]):
        family, fpath, flags = item
        lotus_flags = list(flags)
        if args.verify_models and "--produce-models" not in lotus_flags:
            lotus_flags.append("--produce-models")

        c_flags = [f for f in flags if f != "--quant-epr"]
        c_st, c_dt, _ = run_solver(args.cvc5, c_flags, fpath, args.timeout)

        # When verifying models, feed Lotus a temporary script ending in (get-model)
        # if the original benchmark didn't already include (get-model).
        orig = fpath.read_text(encoding="utf-8", errors="ignore")
        lotus_target = fpath
        temp_model_path = None
        if args.verify_models and "(get-model" not in orig and "(check-sat" in orig:
            temp_model_path = fpath.with_suffix(".getmodel.tmp.smt2")
            temp_model_path.write_text(orig.rstrip() + "\n(get-model)\n", encoding="utf-8")
            lotus_target = temp_model_path
        try:
            l_st, l_dt, l_out = run_solver(args.lotus, lotus_flags, lotus_target, args.timeout)
        finally:
            if temp_model_path is not None and temp_model_path.exists():
                temp_model_path.unlink()

        model_verdict = None
        if args.verify_models and l_st == "sat" and c_st == "sat":
            vscript = extract_model_verification_script(orig, l_out)
            if vscript is not None:
                vpath = fpath.with_suffix(".verify.tmp.smt2")
                try:
                    vpath.write_text(vscript, encoding="utf-8")
                    vflags: List[str] = []
                    if "((as const" in vscript:
                        vflags.append("--arrays-exp")
                    if "set.complement" in vscript:
                        vflags.append("--sets-exp")
                    vst, _, _ = run_solver(args.cvc5, vflags, vpath, args.timeout)
                    model_verdict = vst
                finally:
                    if vpath.exists():
                        vpath.unlink()

        return family, fpath, flags, c_st, c_dt, l_st, l_dt, model_verdict

    done_cnt = 0
    total_cnt = len(items)
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as pool:
        for family, fpath, flags, c_st, c_dt, l_st, l_dt, mver in pool.map(
            test_one, items
        ):
            done_cnt += 1
            if done_cnt % 1000 == 0 or done_cnt == total_cnt:
                print(
                    f"  progress: {done_cnt}/{total_cnt} "
                    f"(agree_sat={counts['agree_sat']}, agree_unsat={counts['agree_unsat']}, "
                    f"mismatches={len(mismatches)}, model_verified={counts['model_verified_sat']})",
                    flush=True,
                )
            cvc5_time += c_dt
            lotus_time += l_dt

            if c_st in ("sat", "unsat") and c_st == l_st:
                cat = f"agree_{c_st}"
            elif c_st.startswith("ERR(") and l_st.startswith("ERR("):
                cat = "agree_err"
            elif (c_st in ("sat", "unsat")) and (l_st in ("sat", "unsat")) and c_st != l_st:
                cat = f"MISMATCH({c_st}_vs_{l_st})"
                mismatches.append((family, fpath, flags, c_st, l_st))
            elif l_st.startswith("ERR(") or c_st.startswith("ERR("):
                cat = "error_diff"
                mismatches.append((family, fpath, flags, c_st, l_st))
            else:
                cat = f"partial(cvc5={c_st},lotus={l_st})"

            counts[cat] += 1
            by_family[family][cat] += 1

            if mver is not None:
                if mver == "sat":
                    counts["model_verified_sat"] += 1
                else:
                    counts[f"MODEL_FAIL({mver})"] += 1
                    model_failures.append((family, fpath, mver, l_st))

    print("\n=== Overall Summary ===")
    for k, v in sorted(counts.items()):
        print(f"  {k}: {v}")
    print(f"Total solver CPU time: cvc5={cvc5_time:.2f}s, lotus={lotus_time:.2f}s")

    print("\n=== By Family ===")
    for fam in sorted(by_family):
        parts = ", ".join(f"{k}={v}" for k, v in sorted(by_family[fam].items()))
        print(f"  {fam}: {parts}")

    if mismatches:
        print(f"\n=== Mismatches / Errors ({len(mismatches)}) ===")
        for fam, fpath, flags, c_st, l_st in mismatches[:80]:
            print(f"  [{fam}] {fpath.name} flags={flags} | cvc5={c_st} | lotus={l_st}")

    if model_failures:
        print(f"\n=== Model Verification Failures ({len(model_failures)}) ===")
        for fam, fpath, mver, l_st in model_failures[:20]:
            print(f"  [{fam}] {fpath.name} | cvc5_model_check={mver} | lotus={l_st}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
