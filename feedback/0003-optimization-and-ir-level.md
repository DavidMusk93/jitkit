---
id: "0003"
title: "An IR level optimizes: target description, declared pipeline, module entry point"
status: done
priority: P1
area: [ir, perf, tooling]
created: 2026-12-16
updated: 2026-12-16
target_gain: "Callers hand the lane unoptimized IR plus an opt level and get optimized machine code; a module built with LLVM-C is a first-class input"
compat: "jitkit_config gains a trailing opt_level field; a zero-initialized config keeps the previous no-optimization behaviour."
---

## Summary

A JIT that emits unoptimized machine code is an assembler with extra steps. The
lane now does the two things that make it an **IR level** rather than a linker
with a suspicious name.

| Concern            | Before                                                             | After                                                                                 |
| ------------------ | ------------------------------------------------------------------ | ------------------------------------------------------------------------------------- |
| Target description | the parsed module kept the caller's triple and layout, often empty | the engine's triple and data layout are attached before verification and optimization |
| Optimization       | none; codegen ran on the module as written                         | `opt_level` 1-3 runs `default<O1/O2/O3>` through `LLVMRunPasses`; 0 stays a no-op     |
| Verification       | once, before codegen                                               | again after the pipeline, so a pass bug is refused instead of mapped                  |
| Input              | IR text only                                                       | IR text (`jitkit_add_ir`) or a module built with LLVM-C (`jitkit_add_module`)         |

`opt_level` is part of the measured configuration: O0 and O3 are different
objects, and the ledger's object hash records which one a receipt describes.

Measured on this host (Xeon E5-2697 v2, gcc 12.2, LLVM 14.0.6, 64 keys, 1,000,000
operations, three runs per level, table and compiled arms from one stream):

| `opt_level` | compiled ns/op                                     | speedup vs interpreter | object bytes | compile CPU ms |
| ----------- | -------------------------------------------------- | ---------------------- | ------------ | -------------- |
| 0           | 29.78–85.23 (host contention; low-noise run 29.78) | 3.22–3.70x             | 3,016        | 26–86          |
| 3           | 25.81–28.34                                        | 3.83–4.18x             | 3,560        | 37–39          |

The pipeline buys roughly 8-10% on the matcher and costs 18% more object bytes.
The optimization gate is what makes this observable without a benchmark: it
compiles the same module at all four levels, runs a reduction at each, and
requires O3's object to be smaller and different from O0's.

## Architecture / Flow

```text
[generator: LLVM-C module or IR text]
              |
              v
[attach triple + DataLayout]
              |
              v
[verifyModule] -> [audited symbol surface]
              |
              v
[opt_level == 0?] -- yes --> [codegen]
              | no
              v
[LLVMRunPasses default<O1|O2|O3>]
              |
              v
[verifyModule again] -> [size bound] -> [object hash] -> [addObjectFile]
```

## Code targets

| Path                  | Role                                                                |
| --------------------- | ------------------------------------------------------------------- |
| `include/jitkit.h`    | trailing `opt_level` field, documented as measured configuration    |
| `include/jitkit_ir.h` | `jitkit_add_module` entry point                                     |
| `src/jitkit.c`        | target attach, pipeline selection, double verification, module path |
| `tests/test_opt.c`    | levels 0-3 preserve semantics; O3 removes dead code                 |
| `tests/test_ir.c`     | kernels built through LLVM-C, including a vector add                |

## Verification gates

| Gate         | Command     | What it proves                                                                                              |
| ------------ | ----------- | ----------------------------------------------------------------------------------------------------------- |
| optimization | `make test` | all four levels compute the same reduction; O3's object is smaller and differs from O0's                    |
| IR level     | `make test` | a module built with LLVM-C compiles, runs, and a module referencing an unpublished symbol is still rejected |
| lane floors  | `make test` | the existing lifecycle, complex and keymatch gates still pass                                               |

## Decision log

| Date       | Decision                                                                                                                                                                                                    |
| ---------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 2026-12-16 | Default `opt_level` is 0, not O2. Existing callers measured unoptimized IR; silently changing the emitted object would invalidate their receipts. New callers opt in and report the level next to the hash. |
| 2026-12-16 | Attach the target machine's triple and data layout unconditionally. A module parsed from text usually has neither, and alignment-sensitive vector code is wrong without them.                               |
| 2026-12-16 | Verify after the pipeline as well. A pass pipeline is code; a damaged module must fail closed before it is mapped.                                                                                          |
| 2026-12-16 | Clamp out-of-range levels (`< 0` to 0, `> 3` to 3) in the lane. The C API takes an `int`, and "probably O2" is worse than a defined boundary.                                                               |
| 2026-12-16 | The module entry point is a separate header (`jitkit_ir.h`) so the common path never needs LLVM headers in the consumer's build.                                                                            |
