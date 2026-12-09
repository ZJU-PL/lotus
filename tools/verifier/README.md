# Verifier tools

This directory contains verification-oriented command-line frontends built on
top of `lib/Verification/` and imported verifier integrations.

Most tools here take LLVM bitcode. `lotus-verify-mosaic` takes Horn clauses in
SMT-LIB2. Boolean programs (`.bp`) are verified by
`build/bin/lotus-dfa-npa --input-format=boolean`, which lives under
`tools/dataflow/`. See [Boolean programs](#boolean-programs) below.

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
```

Several verifier families are optional:

- `lotus-verify-plasma`, `lotus-verify-symabs-ai`, and `lotus-verify-mosaic` are configured by default.
- CLAM tools are built only when `LOTUS_ENABLE_CLAM=ON`.
- SeaHorn tools are built only when `LOTUS_ENABLE_SEAHORN=ON`.
- SMACK frontend (`llvm2bpl`) is built only when `LOTUS_ENABLE_SMACK=ON`.
- `hice-dt` is built only when `LOTUS_ENABLE_HORN_ICE=ON`.
- Boolean-program tools (`lotus-bool-parse`, `lotus-bool-normalize`) are built only when `LOTUS_ENABLE_BOOLEAN_PROGRAM_TOOLS=ON`.

## Tool families

| Tool / family | Availability | Purpose |
| --- | --- | --- |
| `lotus-verify-plasma` | default | Path-expression LLVM Abstract Static Machine for reachability and invariant inference. |
| `lotus-verify-symabs-ai` | default | Abstract-interpretation driver with configurable domains, fragmentation, and memory models. |
| `lotus-verify-mosaic` | default | Parses Horn SMT-LIB2 files and solves them with Mosaic or Z3's bit-vector engine. |
| `clam`, `clam-diff`, `clam-pp` | `LOTUS_ENABLE_CLAM=ON` | CLAM-based abstract interpretation, preprocessing, and JSON differencing. |
| `seahorn`, `seapp`, `seainspect` | `LOTUS_ENABLE_SEAHORN=ON` | SeaHorn verification, preprocessing, and inspection tools. |
| `llvm2bpl` | `LOTUS_ENABLE_SMACK=ON` | SMACK LLVM-to-Boogie translation and verification frontend. |
| `hice-dt` | `LOTUS_ENABLE_HORN_ICE=ON` | ICE-style learning for Horn clauses / Boogie workflows. |
| `lotus-bool-parse`, `lotus-bool-normalize` | `LOTUS_ENABLE_BOOLEAN_PROGRAM_TOOLS=ON` | Preparation tools for the DemandAPA Boolean-program pipeline (they do not verify). |
| `lotus-dfa-npa --input-format=boolean` | default (built under `tools/dataflow/`) | Verifies Boolean programs: reachability of assertions, aborts, and labels. |

## Default tools

### `lotus-verify-plasma`

`lotus-verify-plasma` analyzes LLVM bitcode in two modes: fast native
statement-wise abstract interpretation (no SMT) or SMT-backed `SymAbsAI`
symbolic abstraction (`--symabs`).

Implementation: `tools/verifier/plasma/lotus-verify-plasma.cpp`

```bash
build/bin/lotus-verify-plasma input.bc --function main --abstract-domain Zone
build/bin/lotus-verify-plasma input.bc --interprocedural --check memsafety
build/bin/lotus-verify-plasma input.bc --symabs --abstract-domain "Interval, Zones" --reachability
```

See `tools/verifier/plasma/README.md` for detailed options.

### `lotus-verify-symabs-ai`

`lotus-verify-symabs-ai` is a configurable abstract-interpretation frontend with pluggable
domains and configuration files.

Implementation: `tools/verifier/symabs-ai/lotus-verify-symabs-ai.cpp`

```bash
build/bin/lotus-verify-symabs-ai --list-domains
build/bin/lotus-verify-symabs-ai input.bc --function main --abstract-domain Interval
build/bin/lotus-verify-symabs-ai input.bc --config config/symabs-ai/01_const_function.conf --check-assertions
```

Useful options include `--list-configs`, `--fragment-strategy`,
`--memory-model`, `--widening-delay`, and `--check-memsafety`.

## Boolean programs

To verify a Boolean program, run the NPA dataflow driver in Boolean mode:

```bash
build/bin/lotus-dfa-npa --input-format=boolean --stdout program.bp
build/bin/lotus-dfa-npa --input-format=boolean --stdout \
  --bp-query=SLIC_ERROR_ROUTINE_14:SLIC_ERROR program.bp   # SLAM/SDV-style label
```

`tools/verifier/boolean-program/` holds only the DemandAPA preparation tools
(`lotus-bool-parse`, `lotus-bool-normalize`). Its
[README](boolean-program/README.md) lists every Boolean-program entry point,
explains the output, and covers the SLAM `SLIC_ERROR` convention.

## Optional integrations

- CLAM documentation is in `tools/verifier/clam/README.md`.
- SeaHorn runtime notes are in `tools/verifier/seahorn/sea-rt/README.md`.
- `hice-dt` is the executable built from `third-party/horn-ice/hice-dt/`.

## Related documentation

- `lib/Verification/README.md` documents the verification libraries.
- `config/symabs-ai/README.md` explains SymAbsAI configuration files.
