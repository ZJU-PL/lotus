#!/usr/bin/env python3
"""Compare Lotus and cvc5 on upstream or generated finite bag scripts."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import csv
from pathlib import Path
import re
import shlex
import subprocess

from bags_cases import generate


def run(command, script, timeout):
    try:
        proc = subprocess.run(command, input=script, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return "timeout", ""
    text = proc.stdout + proc.stderr
    statuses = re.findall(r"^(?:un)?sat$|^unknown$", proc.stdout, re.MULTILINE)
    if proc.returncode == 1 and '(error "' in text:
        return "error", text
    if proc.returncode or not statuses:
        return f"failed({proc.returncode})", text
    return ",".join(statuses), text


def compare_generated(args, reference):
    directory = args.results / f"seed-{args.seed}"
    directory.mkdir(parents=True, exist_ok=True)

    def check(case):
        name, script, expected = case
        ref, ref_log = run([reference, "--lang=smt2"], script, args.timeout)
        lotus, lotus_log = run([args.lotus], script, args.timeout)
        if not all(re.fullmatch(r"(?:un)?sat(?:,(?:un)?sat)*", s) for s in (ref, lotus)):
            result = "incomplete"
        elif ref != lotus:
            result = "disagreement"
        elif expected and ref != expected:
            result = "unexpected"
        else:
            result = "match"
        if result != "match":
            (directory / f"{name}.smt2").write_text(script)
            (directory / f"{name}.log").write_text(
                f"expected={expected}\ncvc5={ref}\n{ref_log}\nlotus={lotus}\n{lotus_log}")
        return name, expected, ref, lotus, result

    totals = Counter()
    cases = [case for case in generate(args.generate, args.seed)
             if re.search(args.filter, case[0])]
    if not cases:
        raise SystemExit("no generated cases selected")
    report = directory / "results.csv"
    with report.open("w", newline="") as stream, ThreadPoolExecutor(max_workers=args.jobs) as pool:
        writer = csv.writer(stream)
        writer.writerow(["case", "expected", "cvc5", "lotus", "result"])
        for i, row in enumerate(pool.map(check, cases), 1):
            writer.writerow(row)
            totals[row[-1]] += 1
            if i % 500 == 0:
                stream.flush()
                print(f"{i}/{len(cases)}: {dict(totals)}", flush=True)
    print(f"{len(cases)} scripts: {dict(totals)}; report: {report}")
    return int(totals["match"] != len(cases))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path, help="cvc5 source checkout")
    parser.add_argument("--cvc5", type=Path)
    parser.add_argument("--lotus", type=Path, default=Path("build/bin/lotus-solver-bags"))
    parser.add_argument("--timeout", type=float, default=15.0)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--filter", default=".")
    parser.add_argument("--generate", type=int, metavar="N",
                        help="run N distinct generated scripts instead of upstream files")
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--results", type=Path, default=Path("build/bags-difftest"))
    args = parser.parse_args()
    reference = args.cvc5 or args.checkout / "build/bin/cvc5"
    if args.generate is not None:
        return compare_generated(args, reference)
    files = sorted(f for f in args.checkout.glob("test/regress/cli/regress*/bags/*.smt2")
                   if re.search(args.filter, f.name))
    if not files:
        parser.error("no regression files found")

    def compare(path):
        script = path.read_text()
        # Treat the annotation as an independent oracle. cvc5 otherwise aborts
        # before printing its result when it disagrees with the test author.
        status = re.compile(r"^\s*\(set-info\s+:status\s+(\w+)\)", re.MULTILINE)
        expected = status.findall(script)
        script = status.sub("", script)
        flags = re.search(r"^;\s*COMMAND-LINE:\s*(.+)", script, re.MULTILINE)
        options = shlex.split(flags[1]) if flags else []
        ref, ref_output = run([reference, "--lang=smt2", *options], script, args.timeout)
        lotus, output = run([args.lotus], script, args.timeout)
        if ref == "timeout" and expected and lotus == ",".join(expected):
            print(f"{path.name}: cvc5 timed out; Lotus matches annotation ({lotus})")
            return "reference timeout"
        if ref == lotus == "error":
            error = re.search(r'^; EXPECT: \(error "Parse Error: (.+)"\)', script, re.MULTILINE)
            if error and error[1] in ref_output and error[1] in output:
                return "expected error"
        if ref == lotus and re.fullmatch(r"(?:un)?sat(?:,(?:un)?sat)*", ref):
            if expected and lotus != ",".join(expected):
                print(f"{path.name}: both solvers say {lotus}, annotation says {expected}")
                return "matched despite annotation"
            return ref
        print(f"{path.name}: cvc5={ref} lotus={lotus} {output[:200].strip()}", flush=True)
        return "mismatch"

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = Counter(pool.map(compare, files))
    incomplete = results["reference timeout"] + results["mismatch"]
    print(f"{len(files) - incomplete}/{len(files)} matched: {dict(results)}")
    return int(bool(incomplete))


if __name__ == "__main__":
    raise SystemExit(main())
