# Program Verification

Lotus provides verification infrastructure, preprocessing passes, frontends,
and multiple verification backends based on abstract interpretation and
symbolic reasoning.

| Subdir | Purpose |
|--------|---------|
| **Analysis** | Pre-verification module analyses such as module checking, instruction and loop classification, instruction counting, and test-target extraction. |
| **Driver** | Common verification-driver interface and runner logic for invoking verification engines and normalizing results. |
| **Frontend** | Frontend implementations for verification-oriented input languages; currently contains the Boolean/predicate-program frontend. |
| **Plasma** | Path-expression LLVM Abstract Static Machine: native statement-wise abstract interpretation and optional `--symabs` SMT mode over RegexDAG/WTO engines. See `Plasma/README.md`. |
| **SymAbsAI** | SMT-backed abstract interpretation framework with reusable transfer semantics, fixpoint engines, and abstract domains. See `SymAbsAI/README.md`. |
| **Transform** | IR transformations for verification, including CFG normalization, loop/control-flow rewriting, memory instrumentation, and nondeterminism injection. |
| **Backends** | Lotus-owned build adapters for optional vendored verification backends. |

## Analysis

Pre-verification analysis passes:

- [`Analysis/`](Analysis/) contains module analysis utilities.
- `CheckModule.cpp` verifies module integrity.
- `ClassifyInstructions.cpp` classifies instructions for downstream verification workflows.
- `ClassifyLoops.cpp` performs loop analysis.
- `CountInstr.cpp` counts instructions.
- `GetTestTargets.cpp` extracts candidate verification targets.

## Frontend And Backend

- [`Frontend/`](Frontend/) hosts verification frontends, including the current Boolean/predicate-program parsing and lowering implementation.
- [`Driver/`](Driver/) provides shared driver execution logic and result parsing.

## Verification Backends

- **CLAM**: abstract interpretation with numerical domains and SeaDsa-based heap abstraction.
- **Plasma**: Path-expression LLVM Abstract Static Machine, supporting both fast native instruction-level domains (SMT-free) and an optional `--symabs` SMT-backed mode via SymAbsAI.
- **SymAbsAI**: reusable abstract interpretation framework with SMT-based symbolic abstraction.
- **Mosaic**: bit-precise CHC satisfiability through coordinated bit-vector and integer Spacer instances. The vendored implementation lives under [`third-party/Mosaic/`](../../third-party/Mosaic/).
- **Seahorn**: Horn-clause-based verification.
- **SMACK**: translation from LLVM IR to Boogie-based verification workflows.

The upstream-derived backend implementations and headers live under
`third-party/verification/` and `third-party/Mosaic/`.
`lib/Verification/Backends/` is the Lotus-owned integration boundary.

## Failure-Directed Trimming

[`Transform/FailureDirectedTrimming/`](Transform/FailureDirectedTrimming/)
implements program trimming in the style of Ferles et al. (ESEC/FSE 2017),
including equi-safe reduction, safety-condition inference, and instrumentation
for path pruning.

## Dependencies

- LLVM 14
- Z3
- Boost (for CLAM/CRAB-related components)
- SeaDsa

## References

- CLAM: https://github.com/seahorn/clam
- CRAB: https://github.com/seahorn/crab
- SeaDsa: https://github.com/seahorn/sea-dsa
- Seahorn: https://github.com/seahorn/seahorn
- smack: https://github.com/smackers/smack
