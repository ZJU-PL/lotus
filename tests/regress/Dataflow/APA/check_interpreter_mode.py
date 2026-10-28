from __future__ import annotations

import subprocess
import sys


PREFIX = b"  [interp] "


def main() -> int:
    if len(sys.argv) < 5 or sys.argv[1] not in {"success", "rejection"}:
        raise SystemExit(
            "usage: check_interpreter_mode.py success|rejection EXPECTED -- COMMAND..."
        )
    mode, expected = sys.argv[1], sys.argv[2].encode("ascii")
    if sys.argv[3] != "--":
        raise SystemExit("missing -- before command")
    completed = subprocess.run(sys.argv[4:], capture_output=True, check=False)
    if mode == "success":
        if completed.returncode != 0:
            raise SystemExit(f"command returned {completed.returncode}")
        if completed.stderr != b"":
            raise SystemExit(f"unexpected stderr: {completed.stderr!r}")
        banners = [
            line for line in completed.stdout.splitlines() if line.startswith(PREFIX)
        ]
        if banners != [expected, expected]:
            raise SystemExit(f"interpreter banners differ: {banners!r}")
        return 0
    if completed.returncode == 0:
        raise SystemExit("rejected command returned zero")
    if completed.stdout != b"":
        raise SystemExit(f"unexpected stdout: {completed.stdout!r}")
    # MinGW's stderr uses text-mode CRLF; facts on stdout remain byte-exact.
    error = completed.stderr
    if sys.platform == "win32":
        error = error.replace(b"\r\n", b"\n")
    if error != expected + b"\n":
        raise SystemExit(f"stderr differs: {completed.stderr!r}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
