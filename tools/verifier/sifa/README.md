# Sifa verifier tool

Command-line entrance for **Sifa** (Symbolic Interpretation with Fluid Abstractions) from `lib/Verification/Sifa`.

- **Default:** Instruction-by-instruction transfer (Interval or Octagon domain), **no SMT solver** — fast.
- **--symabs:** SymbolicAbstraction-backed domain (SMT solver) — more precise but slower.

## Build

From the repo root:

```bash
cmake --build build --target lotus-verify-sifa
```

## Usage

```bash
lotus-verify-sifa <bitcode.bc> [options]
```

- **&lt;bitcode.bc&gt;** – LLVM bitcode file (e.g. from `clang -c -emit-llvm` then `opt -mem2reg -instnamer`).
- **--function &lt;name&gt;** – Function to analyze (default: `main` or first defined).
- **--block &lt;label&gt;** – Basic block label to analyze to (default: analyze to return).
- **--interprocedural** – Enable interprocedural analysis across direct calls (ICFG interpreter).
- **--entry &lt;names&gt;** – Entry function(s) for `--interprocedural`, comma-separated.
- **--error-locations** – With `--interprocedural`, check reachability/states at all error calls (`__VERIFIER_error`, `abort`, `__assert_fail`, `llvm.trap`, etc.).
- **--check &lt;spec&gt;** – Route-B property checker (`assert`, `divzero`, `shift`, `overflow`, `null`, `bof`, `memsafety`, `runtime`, `all`; comma-separated).
- **--check-verbose** – Print `[SAFE]` and `[UNREACHABLE]` sites in addition to warnings/errors and summary counts.
- **--abstract-domain &lt;domain&gt;** – Native: `Interval` (default), `Octagon`, `Eq`, `ExplicitValue`, or `both`. With **--symabs**: comma-separated SymAbsAI domains (e.g. `Interval`, `Zones`, `Interval, Zones`).
- **--symabs** – Use SymbolicAbstraction backend (SMT solver). Omit for instruction-by-instruction transfer (no SMT).
- **--represent-all** – Represent unnamed SSA instructions in `--symabs` mode (default `true` for `--check --symabs` to preserve precision/recall on stripped IR; pass `--represent-all=false` for named values only).
- **--reachability** – Only report reachability (no abstract state).
- **--log-level &lt;level&gt;** – Logging verbosity (`none|error|warning|info|progress|debug|trace`).
- **--no-validate-subset** – Disable strict IR subset checks (may crash on unsupported IR).
- **--list-functions** – List functions in the module.
- **--list-blocks** – List basic blocks in the selected function.
- **--verbose** – Print abstract state (with PrettyPrinter).
