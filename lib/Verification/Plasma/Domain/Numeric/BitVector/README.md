# Plasma Bit-Vector Numerical Abstract Domains

This directory implements two bit-vector-sound abstract domain families for LLVM IR inside PLASMA, based on:

1. **TR-1789** — Tushar Sharma, Aditya Thakur, Thomas Reps, *"An Abstract Domain for Bit-Vector Inequalities"* (UW-Madison TR-1789, 2013):
   - Base domains: memory-map **`M`** (`BitVectorMemoryDomain`), modular affine equalities **`E`** (`BitVectorEqualityDomain`, backed by canonical Howell Normal Form and Smith Normal Form over $\mathbb{Z}/(2^w)$), and wrapped bit-vector intervals **`I`** (`BitVectorIntervalDomain`).
   - View-product combinator **`V`** (`ViewProductDomain`) and reduced products **`BVME`**, **`BVI`**, and **`BVMI`** with EUF + endian-aware byte-overlap reduction (Alg. 1 / Example 6), projected modular interval reduction (Alg. 2 / Example 7), Section 7 signedness views ($s_1 = r$, $s_2 = r + 2^{w-1}$), and Z3-backed symbolic concretization/abstraction ($\widehat{\gamma}, \widehat{\alpha}$ in `BitVectorSymbolicAbstraction`).
2. **VMCAI'17** — Tushar Sharma, Thomas Reps, *"Sound Bit-Precise Numerical Domains"* (VMCAI 2017):
   - Bit-vector wrap-around (`WRAP`, Alg. 1), bounded finite disjunction **`FD_k[A]`** (`FiniteDisjunctiveDomain`) with $\omega$-reduction, box-distance merging $\mathcal{D}$, `!=` splitting, and terminating distance-matched powerset widening.
   - Bit-vector-sound wrappers **`BVS[A]`** (`BitVectorSoundDomain`) and **`BVSFD_k[A]`** (`BitVectorSoundFiniteDisjunctiveDomain`) over existing Plasma numerical domains (`Octagon`, `Zone`, `PackedOctagon`, `PackedZone`, `Interval`), plus **`BitVectorReinterpreter`** implementing all 22 rules of Figure 5 (`BVSFD_k[A[V; V']]`, `BVSFD_k^{INT}[A[t; V]]`, `DependentVoc_t`, `LazyWrap^{type}`, and lazy/eager relational composition).

---

## Module Layout

- **Public headers**: `include/Verification/Plasma/Domain/Numeric/BitVector/`
  - Entry header: `BitVectorDomains.h` (re-exported by `NumericDomain.h`)
  - TR-1789: `BitVectorSmithNormalForm.h`, `BitVectorMemoryDomain.h`, `BitVectorEqualityDomain.h`, `BitVectorIntervalDomain.h`, `ViewProductDomain.h`, `BitVectorMemoryEqualityDomain.h`, `BitVectorInequalityDomain.h`, `BitVectorMemoryInequalityDomain.h`, `BitVectorSymbolicAbstraction.h`
  - VMCAI'17: `BitVectorWrap.h`, `FiniteDisjunctiveDomain.h`, `BitVectorSoundDomain.h`, `BitVectorSoundFiniteDisjunctiveDomain.h`, `BitVectorReinterpretation.h`
  - Internal helpers & non-intrusive base-domain adapters: `BitVectorDetail.h`
- **Implementations**: `lib/Verification/Plasma/Domain/Numeric/BitVector/`
  - `BitVectorSmithNormalForm.cpp`, `BitVectorSymbolicAbstraction.cpp`
- **Integration**:
  - Property checking: `lib/Verification/Plasma/Checker/PropertyCheckerRelationalDomains.cpp`
  - CLI (`lotus-verify-plasma --abstract-domain=...`): `BVSOctagon`, `BVSFD2Octagon`, `BVSFD4Octagon`, `BVSFD8Octagon`, `BVSZone`, `BVSFD2Zone`, `BVSFD4Zone`, `BVME`, `BVI`, `BVMI`
- **Unit & Soundness Tests**: `tests/unit/Verification/Plasma/PlasmaBitVector*`
  - Run with: `./build/bin/tests/verification_tests --gtest_filter="PlasmaBitVector*"`

---

## Structural Limitations & Design Trade-offs

Because this module bridges theoretical bit-vector domains onto full LLVM IR while keeping Plasma's existing core numerical domains (`Interval`, `Zone`, `Octagon`, `PackedZone`, `PackedOctagon`) unmodified, several structural boundaries and trade-offs should be kept in mind when maintaining or extending it:

### 1. Paper Language (`L(ELang)`) vs. Full LLVM IR Surface
The source papers define semantics over a small core language with fixed-width linear assignments, simple casts, and single-variable branches. Real LLVM IR introduces a much larger surface area:
- `i1` two's-complement signedness (`1` represents signed `-1`, reversing signed comparison order relative to unsigned `{0, 1}`, and `sext i1` maps `1 -> -1`),
- `nsw`/`nuw` poison flags (underlying `base.post` may assume no-UB, whereas bit-vector soundness requires `WrapPolicy::StrictWrapping` on modular overflow),
- `undef`/`poison`, integer widths `> 64` (e.g., `i128`), opaque `ConstantExpr`, `volatile`/`atomic` accesses, `SwitchInst`, `InvokeInst` with mixed pointer/integer `PHINode`s, and compound boolean branch trees (`and`/`or`/`select`),
- 64-bit representation limits (`int64_t` DBM bounds, `INT64_MIN` negation, `UINT64_MAX + 1` wrapping, shifts by `>= 64`).

Outside the supported linear/cast/comparison/PHI subset, transfers intentionally fall back to conservative wrapping or sound havoc (`forget`).

### 2. Lazy-Wrapping Escape Boundaries (`BVS` / `BVSFD`)
In lazy mode (`postBitVectorSound`), `BVS` and `BVSFD` keep linear arithmetic (`Add`, `Sub`, constant `Mul`/`Shl`) and `Trunc` results as **unwrapped mathematical integers** inside the base domain state, deferring `LazyWrap` until observations (branches, upcasts, non-linear ops, calls/returns). However, underlying Plasma domains assume variables already lie in their signed machine range.

Consequently, **every delegation point into the underlying base domain** (`base.post`, `base.assumeCondition`, `base.postCall`, `base.postReturn`, non-linear instructions, switch/compound conditions, mixed pointer/integer PHIs) is a soundness-critical escape boundary that must materialize (wrap) any lazy operands first. Today, these boundaries are guarded individually using `wrapOperandIfOutOfRange` / `wrapConditionTree` heuristics rather than a single explicit per-state `dirtyUnwrapped` variable set. When adding new transfer paths or delegating to `base.*`, always wrap before delegating.

### 3. Non-Intrusive Base-Domain Adapters & Approximation Limits
- **Zero intrusion into core numeric domains**: Operations needed by `WRAP` and lazy transfer (`shiftVar`, `assignAffineUnwrapped`, `addConstraints`, direct DBM difference/sum queries) live strictly in `BitVectorDetail.h` using existing public APIs of `Interval`/`Zone`/`Octagon`/`PackedZone`/`PackedOctagon`. In particular, `shiftVar` and self-referencing `assignAffineUnwrapped` emulate unwrapped updates via `renameVars -> addConstraints (with +1 temporary pack headroom) -> forgetVars`.
- **Base-domain expressiveness**: Relational precision is bounded by the underlying carrier — e.g., `Zone`/`PackedZone` drop sum relations (`x + y = c`), `Octagon`/`Zone` drop 3-variable equalities, and 64-bit unsigned displacements (`±2^64`) that cannot fit in `int64_t` DBMs fall back soundly to interval re-bounding after `forget`.
- **Backward transfer disabled on `BVS`/`BVSFD`**: `supportsBackwardPost()` returns `false` because mathematical-integer preimage operators in base domains are unsound over lazily unwrapped bit-vector states.
- **Memory model in `M`/`BVME`/`BVMI`**: Tracks affine address expressions, functional stores, and endian-aware constant byte views rather than a full alias-region heap; volatile/atomic operations, non-integer/wide stores, and potentially mutating calls conservatively clear cached memory facts.

---

## Recommended Evolution & Verification Practices

Rather than relying on repeated manual code audits to uncover LLVM IR edge cases:
1. **Differential LLVM IR Fuzzing + Sanitizers**: Fuzz small random CFGs (`i1`, `i4`, `i8`, `i64` mixing `nsw`/`nuw`, loops, `switch`, calls, `undef`) against a concrete interpreter (exhaustive for `i1`/`i4`) or Z3 oracle under **ASan + UBSan**.
2. **Single Materialization Gate**: Consider tracking an explicit `dirtyUnwrapped` variable set in `BVS`/`BVSFD` states (or transitions) and routing every `base.*` delegation through one wrapper that flushes dirty variables automatically.
3. **Keep Custom Transfers Minimal**: Prefer handling only high-value linear/cast/branch patterns directly and delegating rare IR shapes conservatively through the single wrap-and-delegate or havoc path.
