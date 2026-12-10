import difflib
import re
import subprocess
import sys


FAST_MARKER = b", construction=fast"
TIMING_FIELDS = re.compile(
    rb", (?:semantic_star|metadata|scoring|heap|ranking)_ns=\d+"
)


def solve(executable, input_file, analysis, *options, trace=True):
    command = [
        executable, input_file, f"--analysis={analysis}", "--ordering=hybrid-no-star",
        "--elim-method=state", "--interp=generic", "--order-seed=6",
        "--dump-exprs", "--stdout", *options,
    ]
    if trace:
        command.append("--order-trace")
    result = subprocess.run(command, capture_output=True, check=False)
    if result.returncode or result.stderr:
        raise SystemExit(f"{command!r} returned {result.returncode}: {result.stderr!r}")
    return result.stdout.splitlines()


def compare(expected, observed, mode):
    if expected != observed:
        delta = difflib.diff_bytes(
            difflib.unified_diff, expected, observed, b"default", mode,
            lineterm=b"",
        )
        sys.stderr.buffer.write(b"\n".join(delta) + b"\n")
        raise SystemExit(1)


def check_output(lines, fast):
    for prefix in (b"  [order-step] ", b"  [order-score] ", b"  [expr] "):
        if not any(line.startswith(prefix) for line in lines):
            raise SystemExit(f"missing {prefix!r} from solve output")
    if not any(b" IN: " in line for line in lines):
        raise SystemExit("missing reaching-definitions facts")
    diagnostics = [line for line in lines if line.startswith(b"  [ordering] ")]
    if not diagnostics or any(line.endswith(FAST_MARKER) != fast for line in diagnostics):
        raise SystemExit(f"unexpected construction mode for fast={fast}: {diagnostics!r}")
    return [
        TIMING_FIELDS.sub(b"", line.replace(FAST_MARKER, b""))
        if line.startswith((b"  [ordering] ", b"  [solver] ")) else line
        for line in lines
        if not line.startswith(b"  [timing] ")
    ]


def facts(lines):
    result = [line for line in lines if b" IN: " in line or b" OUT: " in line]
    if not result:
        raise SystemExit("missing reaching-definitions facts")
    return result


def main():
    executable, input_file = sys.argv[1:]
    default = check_output(solve(executable, input_file, "reaching_defs"), False)
    off = solve(executable, input_file, "reaching_defs", "--order-fast-construction=false")
    on = solve(executable, input_file, "reaching_defs", "--order-fast-construction=true")
    compare(default, check_output(off, False), b"explicitly off")
    compare(default, check_output(on, True), b"enabled")
    comma_list = solve(executable, input_file, ",reaching_defs,", "--order-fast-construction")
    # The CLI banner prints the original analysis argument.
    comma_list[0] = comma_list[0].replace(b"clients=,reaching_defs,,", b"clients=reaching_defs,")
    compare(default, check_output(comma_list, True), b"enabled with empty analysis entries")
    scc_flag = "--order-scc-prefix-construction"
    scc = solve(executable, input_file, "reaching_defs", "--order-fast-construction",
                scc_flag, trace=False)
    diagnostics = [line for line in scc if line.startswith(b"  [ordering] ")]
    # The fixture has a loop in helper and a DAG in main.
    for marker in (b", construction=scc-prefix", b", construction=scc"):
        if sum(line.endswith(marker) for line in diagnostics) != 1:
            raise SystemExit(f"unexpected SCC diagnostics: {diagnostics!r}")
    compare(facts(default), facts(scc), b"SCC prefix facts")
    traced_scc = solve(executable, input_file, "reaching_defs",
                       "--order-fast-construction", scc_flag)
    compare(default, check_output(traced_scc, True), b"SCC prefix with tracing")


if __name__ == "__main__":
    main()
