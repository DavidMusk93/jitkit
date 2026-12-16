---
id: "0004"
title: "The schema-decode floor is a host claim, not a lane property"
status: done
priority: P1
area: [perf, measurement, docs]
created: 2026-12-16
updated: 2026-12-16
target_gain: "A portable gate that cannot go red because the baseline compiler or the CPU changed, plus a calibrated floor for hosts that were verified"
compat: "`make test` now asserts schema-decode correctness; `make test-floor` asserts the 1.05x magnitude that CI runs."
---

## Summary

`make test` asserted `jitkit_schema_decode demo 1.05`. On a Xeon E5-2697 v2 host
with gcc 12.2 the same example measures **0.80-0.90x**: the fused compiled arm is
slower than the `-O2` C arm at every optimization level.

```text
host                        compiler   schema-decode      source
Xeon 8457C                   gcc 8.3    1.36x (0.85-1.36 range over runs)  feedback/0001
ubuntu-22.04 CI             gcc 11     1.09x              feedback/0001
Xeon E5-2697 v2 (4 vCPU)    gcc 12.2   0.80-0.90x         this note
```

Two variables moved under the same floor: a newer baseline compiler makes the C
arm faster, and an older, smaller-cache CPU makes a fused decoder's instruction
footprint expensive. Neither is a property of the lane, and a floor that fails
for them teaches readers to lower floors instead of reading receipts.

| Gate              | Asserts                                                        | Where it runs                       |
| ----------------- | -------------------------------------------------------------- | ----------------------------------- |
| `make test`       | both arms agree on the row digest and the run reports a number | every host                          |
| `make test-floor` | the calibrated 1.05x magnitude (`SCHEMA_FLOOR`)                | CI and hosts whose receipt shows it |

The `keymatch` floor stays in the portable suite: its ratio is plan-determined
(the interpreter's cost grows with the key set, the compiled matcher's does not)
and it measured 3.2-4.8x on both hosts.

## What this note does not claim

That the fused decoder is a bad idea. It claims the opposite of a portable
number: on a host where the compiled arm loses, the honest output is the number
plus the host identity, which is what `docs/receipts/` records. The example
exists so the sign of the result is observable; a sign that flips with the host
is information, and hiding it behind a lower floor would delete it.

## Code targets

| Path                                               | Role                                                                        |
| -------------------------------------------------- | --------------------------------------------------------------------------- |
| `Makefile`                                         | `SCHEMA_FLOOR`, `make test` (correctness) and `make test-floor` (magnitude) |
| `docs/receipts/host-xeon-e5-2697-v2-2026-12-16.md` | the failing sign, with the commands                                         |
| `docs/demo.md`                                     | the walkthrough states which host each number came from                     |

## Verification gates

| Gate             | Command                            | What it proves                                                                  |
| ---------------- | ---------------------------------- | ------------------------------------------------------------------------------- |
| portable suite   | `make test`                        | correctness still holds where the magnitude does not                            |
| calibrated floor | `make test-floor SCHEMA_FLOOR=0.0` | the floor path itself runs; 0.0 is a measurement, not a pass                    |
| receipt          | `docs/receipts/...`                | the host, the compiler, the LLVM identity and the numbers are recorded together |

## Decision log

| Date       | Decision                                                                                                                                                                                                                            |
| ---------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 2026-12-16 | Split the assertion instead of lowering the floor. Lowering it would have made three different hosts agree on a number none of them measured.                                                                                       |
| 2026-12-16 | `keymatch` keeps its 2.0x floor in the portable suite because the ratio is plan-determined; only the schema example's magnitude moved out.                                                                                          |
| 2026-12-16 | CI runs `make test-floor`, so the magnitude is still enforced where it was calibrated.                                                                                                                                              |
| 2026-12-16 | The next step for the schema example is the plan, not the floor: the compiled arm's per-slot dispatch has a large instruction footprint on this CPU, which is a layout problem an IR-level generator can fix and a JIT lane cannot. |
