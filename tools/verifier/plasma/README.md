# `lotus-verify-plasma` — PLASMA CLI Verifier

Command-line frontend for **PLASMA** (*Path-expression LLVM Abstract Static Machine*, `lib/Verification/Plasma/`).

PLASMA supports **two execution modes**:

1. **Native statement/instruction-wise abstract interpretation (Default)** — Pure C++ abstract domains (`Interval`, `Zone`, `PackedZone`, `Octagon`, `PackedOctagon`, `SplitWrapped`, `KnownBits`, `Congruence`, `Gauge`, reduced products, `MemoryPackedZone`, `MemoryPackedOctagon`, `Eq`, `ExplicitValue`, etc.) with **no SMT solver**. Fast and scalable for whole-module interprocedural analysis and property checking.
2. **SymAbsAI SMT-backed mode (`--symabs`)** — Delegates whole-block / acyclic-fragment transfer to `Verification/SymAbsAI` using Z3 (`Interval`, `Zones`, `NumRels`, `Congruence`, `Equality`, `BitMask/Single`, `RegionValues`, `MemRange`, `ValidRegion`, etc.). Slower due to SMT queries, often tighter within complex bitvector fragments.

---

## Build

```bash
cmake --build build --target lotus-verify-plasma -j8
```

---

## Quick Start

```bash
# 1. Inspect available native and SymAbsAI domains
./build/bin/lotus-verify-plasma --list-domains

# 2. Mode 1 (Native, default): fast intraprocedural analysis
./build/bin/lotus-verify-plasma program.bc --function=foo --abstract-domain=Zone

# 3. Mode 1 (Native): interprocedural property checking with SeaDSA region memory
./build/bin/lotus-verify-plasma program.bc --interprocedural \
  --abstract-domain=PackedZone --alias-analysis=seadsa-ci \
  --check=memsafety --backward-refinement

# 4. Switch fixpoint engine from RegexDAG (default) to Bourdoncle WTO
./build/bin/lotus-verify-plasma program.bc --engine=wto --abstract-domain=PackedOctagon

# 5. Mode 2 (SymAbsAI / Z3 SMT): precise bitvector/numeric invariants
./build/bin/lotus-verify-plasma program.bc --symabs \
  --abstract-domain="Interval, Zones" --widening-delay=20 --symabs-timeout=1000

# 6. Interprocedural reachability / error-location scan
./build/bin/lotus-verify-plasma program.bc --interprocedural --error-locations --reachability
```

---

## CLI Options Reference

### Targets & Inspection
- `<bitcode.bc>` — Input LLVM bitcode file.
- `--function=<name>` — Target function to analyze (default: `main`, or first defined function).
- `--block=<label>` — Target basic block label or `[idx]`/`#idx` (default: analyze to function return).
- `--interprocedural` — Enable interprocedural analysis from `--entry` (or `--function`).
- `--entry=<name1,name2,...>` — Comma-separated entry functions (requires `--interprocedural`).
- `--error-locations` — Check all error traps (`__VERIFIER_error`, `abort`, `__assert_fail`, `llvm.trap`, etc.) across the module (requires `--interprocedural`).
- `--list-functions` — Print defined functions in the bitcode module and exit.
- `--list-blocks` — Print basic blocks of the selected function and exit.
- `--list-domains` — Print all supported Native and `--symabs` abstract domains and exit.

### Mode & Abstract Domain Selection
- `--symabs` — Enable SMT-backed `SymAbsAI` mode (omit for default Native statement-wise mode).
- `--abstract-domain=<spec>` — Select domain(s):
  - **Native mode (default `Interval`)**: `Interval`, `Zone`, `PackedZone`, `Octagon`, `PackedOctagon`, `Wrapped`, `SplitWrapped` (`SplitWrappedInterval`), `KnownBits` (`TNum`), `Congruence`, `Gauge`, `IntervalCongruence`, `WrappedCongruence`, `SplitWrappedCongruence`, `SplitWrappedKnownBits`, `GaugeCongruence`, `GaugeSplitWrapped`, `ZoneCongruence`, `ZoneSplitWrapped`, `PackedZoneSplitWrapped`, `ZoneSplitWrappedKnownBits`, `PackedZoneSplitWrappedKnownBits`, `OctagonCongruence`, `OctagonSplitWrapped`, `PackedOctagonSplitWrapped`, `OctagonSplitWrappedKnownBits`, `PackedOctagonSplitWrappedKnownBits`, `BVSOctagon`, `BVSFD2Octagon`, `BVSFD4Octagon`, `BVSFD8Octagon`, `BVSZone`, `BVSFD2Zone`, `BVSFD4Zone`, `BVME`, `BVI`, `BVMI`, `Sign`, `SignExplicitValue`, `TermSplitWrapped`, `PartitionedInterval`, `PartitionedSplitWrapped`, `MemoryPackedZone`, `MemoryPackedOctagon`, `Uninitialized`, `Lifetime`, `Eq`, `ExplicitValue`, or `both` (`Interval` + `Octagon`).
  - **SymAbs mode (`--symabs`)**: Comma-separated `SymAbsAI` registrations (e.g., `Interval`, `Zones`, `"Interval, Zones"`, `NumRels`, `Congruence`, `Equality`, `BitMask/Single`, `RegionValues`, `MemRange`, `ValidRegion`, `ConstRegion`, `VarRegion`, `MemRegion`, `NoAlias`).
- `--reachability` — Only check reachability (no invariant output).

### Fixpoint Engine, Loops & Interprocedural Calls
- `--engine=<regex|wto>` — Fixpoint engine: `regex` (`RegexDAG`, default) or `wto` (Bourdoncle WTO).
- `--loop-widen-delay=<N>` — Loop iterations/unrollings before first widening (default: `2`).
- `--no-narrowing` — Disable descending narrowing after widening.
- `--narrowing-iterations=<N>` — Max narrowing steps per loop (default: `2`).
- `--no-thresholds` — Disable static threshold widening extracted from IR comparisons/switches.
- `--max-call-cache=<N>` — Bound functional summary cache entries per callee (default: unbounded).
- `--interprocedural-recursive` — Compute precise summaries for recursive SCCs (default: off, CLAM-style conservative top).
- `--max-relational-vars=<N>` — Maximum tracked matrix variables in `Zone` / `Octagon` (default: `512`).
- `--max-pack-size=<N>` — Maximum pack size in `PackedZone` / `PackedOctagon` (default: `128`).
- `--max-partitions=<N>` — Maximum simultaneous partitions in `PartitioningDomain` (default: `32`).
- `--max-partition-key-vars=<N>` — Maximum predicate bindings per partition key (default: `8`).

### IR Preprocessing & Memory / Alias Analysis
- `--preprocess` / `--no-preprocess` — Run `VerificationPreprocess` passes before analysis (default: on).
- `--devirt` — Devirtualize closed indirect calls during preprocessing (default: on).
- `--peel-loops` — Peel first iteration of small loops during preprocessing (default: off).
- `--lower-unsigned-icmp` — Lower unsigned range-check comparisons during preprocessing (default: off).
- `--alias-analysis=<variant>` — Alias backend for region memory: `seadsa-ci` (default), `seadsa`, `sparrow`, `sparrow-1cfa`, `sparrow-2cfa`, `dyck`, `off`.

### Property Checking & Warning Refinement
- `--check=<spec>` — Comma-separated checks: `assert`, `divzero`, `shift`, `overflow`, `uoverflow`, `null`, `bof`, `uaf`, `double-free`, `uninitialized-read`, `alignment`, `ptrcompare`, `memsafety`, `memory-all`, `runtime`, `all`.
- For LLVM shifts, `shift` checks the count. For valid counts, `overflow` checks `shl nsw` and `uoverflow` checks `shl nuw`. Both checks apply when both flags are present. An unflagged `shl` carries no source-level signedness, so these checks cannot rule out C signed left-shift overflow.
- `--check-verbose` — Include `[SAFE]` and `[UNREACHABLE]` sites in output.
- `--backward-refinement` — Enable forward-backward warning refinement over candidate warning sites.
- `--backward-refinement-depth=<N>` — Predecessor CFG hops for backward refinement (default: `4`).
- `--context-diagnosis` — Run demand-driven calling-context diagnosis on interprocedural warnings/errors.

### SymAbsAI-Only Options (`--symabs`)
- `--represent-all` — Track unnamed SSA values in addition to named symbols (enabled by default in `--check --symabs`).
- `--widening-delay=<N>` — Delay in the SMT strongest-consequence loop before widening (default: `20` in CLI `--symabs`).
- `--widening-frequency=<N>` — Widening cadence after delay (must be `>= 1`).
- `--symabs-timeout=<ms>` — Per-query Z3 timeout in ms (default: `1000`, `0` = unlimited).
- `--no-validate-subset` — Skip strict IR subset validation in `--symabs` mode.

### Diagnostics
- `--log-level=<level>` — `none|error|warning|info|progress|debug|trace`.
- `--verbose` — Print detailed abstract states / HTML-capable `PrettyPrinter` output.
