import re
import subprocess
import sys


COMPILE = "--inter-prefix-eval"
REUSE = "--inter-prefix-reuse-workspace"
SHARE = "--inter-prefix-share-procedure-plans"
PUBLISH = "--inter-prefix-publish-query-slots"
COUNTS = re.compile(rb"  \[context-prefix\] plans=(\d+), epochs=(\d+), "
                    rb"delegated_ops=(\d+), workspace_reuses=(\d+), prepare_ns=\d+")
SHARED = re.compile(rb"  \[context-prefix-sharing\] hits=(\d+)")
PUBLISHED = re.compile(rb"  \[context-prefix-publication\] slot_epochs=(\d+)")


def solve(command, *flags, rejection=None):
    result = subprocess.run([*command, *flags], capture_output=True, check=False)
    if rejection:
        if result.returncode == 0 or rejection not in result.stderr:
            raise SystemExit(f"expected {rejection!r}, got {result.stderr!r}")
        return
    if result.returncode or result.stderr:
        raise SystemExit(f"{flags!r} failed with {result.returncode}: {result.stderr!r}")
    records = [line for line in result.stdout.splitlines() if b" IN [" in line]
    if not records or b"[solver] status=ok" not in result.stdout:
        raise SystemExit("missing facts or successful solve status")
    counts = COUNTS.search(result.stdout)
    shared = SHARED.search(result.stdout)
    published = PUBLISHED.search(result.stdout)
    if PUBLISH in flags:
        if not published or not counts or published[1] != counts[2]:
            raise SystemExit("expected every successful Local epoch to publish from query slots")
    elif published:
        raise SystemExit("query slot publication ran without opt-in")
    return records, tuple(map(int, counts.groups())) if counts else None, int(shared[1]) if shared else 0


def main():
    executable, fixture = sys.argv[1:]
    command = [executable, fixture, "--analysis=inter_nonnull",
               "--entry-function=main", "--elim-method=state", "--ordering=hybrid-no-star",
               "--order-seed=6", "--dump-profile", "--stdout"]
    baseline, off_counts, off_hits = solve(command)
    entries = {}
    for line in baseline:
        if not line.startswith(b"  walk.i0 IN [") or b"%nested =" in line:
            continue
        context, _, members = line.partition(b"]]: ")
        call = b"first" if b"%first =" in context else b"second"
        entries[call] = b"walk.arg1" in members.split(b",")
    if entries != {b"first": True, b"second": False}:
        raise SystemExit(f"expected distinct direct callee entry facts: {entries}")
    fresh, fresh_counts, fresh_hits = solve(command, COMPILE)
    reuse, reuse_counts, reuse_hits = solve(command, COMPILE, REUSE)
    if not baseline == fresh == reuse:
        raise SystemExit("compiled interpretation changed context IN facts")
    if off_counts or not fresh_counts or not reuse_counts or any((off_hits, fresh_hits, reuse_hits)):
        raise SystemExit("unexpected prefix evaluation diagnostics")
    plans, epochs, delegated, reused = fresh_counts
    if plans < 3 or epochs <= plans or delegated == 0 or reused != 0:
        raise SystemExit(f"insufficient recursive prefix coverage: {fresh_counts}")
    if reuse_counts[:3] != fresh_counts[:3] or reuse_counts[3] == 0:
        raise SystemExit(f"workspace reuse changed coverage or never ran: {reuse_counts}")
    sparse, sparse_counts, sparse_hits = solve(command, COMPILE, "--order-sparse")
    shared, shared_counts, shared_hits = solve(command, COMPILE, "--order-sparse", SHARE)
    if sparse != shared or sparse_counts is None or shared_counts is None:
        raise SystemExit("procedure plan sharing changed context IN facts or omitted counts")
    if (sparse_counts[0], shared_counts[0], sparse_hits, shared_hits) != (6, 2, 0, 4):
        raise SystemExit(f"expected two shared plans and four hits: {sparse_counts}, {shared_counts}, {shared_hits}")
    if sparse_counts[1] != shared_counts[1] or shared_counts[3] != 0:
        raise SystemExit("procedure plan sharing changed epoch or workspace coverage")
    published = solve(command, COMPILE, "--order-sparse", SHARE, PUBLISH)
    if published != (shared, shared_counts, shared_hits):
        raise SystemExit("query slot publication changed context IN facts or work")
    solve(command, COMPILE, "--order-sparse", PUBLISH,
          rejection=b"--inter-prefix-publish-query-slots requires --inter-prefix-share-procedure-plans")
    solve(command, SHARE, rejection=b"--inter-prefix-share-procedure-plans requires")
    solve(command, COMPILE, SHARE, rejection=b"--inter-prefix-share-procedure-plans requires")
    solve(command, COMPILE, REUSE, "--order-sparse", SHARE,
          rejection=b"--inter-prefix-share-procedure-plans requires")
    solve(command, REUSE, rejection=b"--inter-prefix-reuse-workspace requires --inter-prefix-eval")
    solve(command, COMPILE, "--inter-engine=expanded",
          rejection=b"--inter-prefix-eval requires generic state inter_nonnull with context")


if __name__ == "__main__":
    main()
