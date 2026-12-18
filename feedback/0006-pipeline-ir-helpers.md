---
id: "0006"
title: "Carry measured pipeline patterns into jitkit: masked add, pipeline override and feature query"
status: done
priority: P1
area: [api, ir, pipeline, target]
created: 2026-12-18
updated: 2026-12-18
target_gain: "Keep repeatable LLVM patterns and adaptation controls in the shared C lane instead of each generator"
compat: "Existing opt_level and NULL pipeline keep their defaults; helpers are additive."
---

## Summary

ai-gen's flow CPU-pipeline work produced three reusable patterns that should
not stay private to one generator. jitkit now owns them:

1. `jitkit_ir_masked_add` emits `added = acc + atom`, `passthru = freeze(acc)`,
   `next = select(mask, added, passthru)`. Without the freeze passthru, LLVM's
   O3 InstCombine sinks the select into the atom, replacing one merge-masked
   vector add with a masked materialization plus an unconditional add. The
   helper keeps plain LLVM-C IR and is now called by ai-gen's vector codegen.
2. `jitkit_config.pipeline` is an optional bounded pass-pipeline override
   (non-empty, under 256 bytes). NULL preserves `default<O1|O2|O3>` from
   `opt_level`; non-NULL runs the explicit pipeline after verification and
   before the existing post-pass verification, object-size bound and hash.
3. `jitkit_target_has_feature` reads the effective target snapshot's feature
   list so a generator can make an explicit, receiptable adaptation decision
   without parsing host CPUID or hard-coding a machine name.

This is a capability and pattern deposit, not a claim that every generator
speeds up. The ai-gen paired flow grid measured the concrete value of the
masked-add pattern plus sum-width packing and 32-bit multiply specialization:
Q1 vector fell from 6.705 ms to 6.292 ms at SF1 and 13.447 ms to 12.586 ms at
SF2, about 6% on the physical host. Q6 stayed within its memory-bound noise
band. The measured result lives in ai-gen; jitkit owns the reusable mechanism.

## Architecture / Flow

```text
graph: flat
[generator in ordinary C with LLVM-C]
                         |
[jitkit_ir_masked_add: freeze passthru + select] + [bounded config pipeline]
                         |
[jitkit add_module: verify -> pipeline -> verify -> emit -> hash -> LLJIT]
                         |
[jitkit_target_has_feature: explicit decision from target snapshot]
```

## Code targets

| Target              | Change                                                                 |
| ------------------- | ---------------------------------------------------------------------- |
| include/jitkit.h    | Bounded pipeline field, feature query declaration, pipeline byte bound |
| src/jitkit.c        | Pipeline validation/override and target feature parser                 |
| include/jitkit_ir.h | Masked-add helper contract                                             |
| tests/test_ir.c     | Freeze/select IR check and runtime masked-add lane                     |
| tests/test_opt.c    | Explicit O3 pipeline override and empty-pipeline rejection             |
| tests/test_target.c | Synthetic feature parsing for enabled, disabled, absent and null cases |
| README.md           | Document the new shared capabilities and their boundaries              |

## Verification gates

`make test` passes every existing lane, optimization, target, IR, keymatch and
schema-decode gate; `jitkit_opt_gates` reports `pipeline_override:true`;
`jitkit_ir_gates` inspects the module before compilation for freeze/select and
executes an eight-lane masked update with active and inactive lanes;
`jitkit_target_gates` checks synthetic feature strings. `make test-filc`,
`make test-asan`, `make lint-docs` and `make lint-public` remain required before
commit. The generated-object hash still belongs to every receipt; a custom
pipeline must be recorded by its caller as part of the measured configuration.

## Decision log

| Observation                                               | Decision                                                                   |
| --------------------------------------------------------- | -------------------------------------------------------------------------- |
| ai-gen needed freeze passthru to keep merge-masked vpaddq | Add the exact LLVM-C pattern as a library helper; do not add a builder DSL |
| Pipeline experiments need more than O0-O3                 | Allow an explicit bounded pipeline; keep NULL/opt_level compatible         |
| Generators choose code from data and target features      | Expose feature query over the owned target snapshot, not host probing      |
| A helper alone is not a speed claim                       | Keep ai-gen paired receipts as the performance evidence; jitkit proves API |
| Custom pipelines can be arbitrary code                    | Validate before and after, preserve object bound, hash and ledger          |
