---
id: "0002"
title: "Pure C lane: LLVM's C API, no C++ translation unit, kernel-observed ledger"
status: done
priority: P1
area: [language, ir, tooling, perf]
created: 2026-12-16
updated: 2026-12-16
target_gain: "One language across the lane and its generators; the ledger reads the kernel's mapping table instead of a C++ memory-manager hook"
compat: "src/jitkit_engine.cpp is deleted; src/jitkit.c is the lane. The C API in jitkit.h is unchanged apart from the trailing opt_level field. No C++ consumer exists any more."
---

## Summary

The lane was a C++ translation unit behind a C API. That cost three things: a
C++ ABI to pin, a discouraged second language in a project whose generators are
C, and a Fil-C gate that could never run over the code being measured. It is now
one C11 file calling LLVM's C API, and the measurement it makes no longer depends
on a C++ hook.

| Concern           | Before                                                     | After                                                                                          |
| ----------------- | ---------------------------------------------------------- | ---------------------------------------------------------------------------------------------- |
| Lane source       | `src/jitkit_engine.cpp` (C++17, ORC v2 C++ interfaces)     | `src/jitkit.c` (C11, `llvm-c/` only)                                                           |
| Optimization      | none exposed; IR emitted as written                        | `opt_level` 0-3 via `LLVMRunPasses` on target-attached modules                                 |
| Mapping ledger    | custom `JITLinkMemoryManager` wrapper counting allocations | sum of anonymous executable pages in `/proc/self/maps`, above a per-lane baseline              |
| Generator surface | emit IR text by hand                                       | IR text, or a module built with LLVM-C (`jitkit_add_module`)                                   |
| Development gate  | ASan only (Fil-C could not link)                           | Fil-C over every C file that does not call LLVM, and a re-measured boundary probe for the rest |
| Release build     | Zig `c++` frontend                                         | Zig `cc`                                                                                       |

```text
        generator (C, LLVM-C or an emitter)
                     |
                     v
        +-------------------------+
        | src/jitkit_plan.c       |  plan -> IR text          (Fil-C gated)
        | src/jitkit_ledger.c     |  maps parser + arithmetic (Fil-C gated)
        +-----------+-------------+
                    |
                    v   jitkit_add_ir / jitkit_add_module
        +-------------------------+
        | src/jitkit.c            |  verify, optimize, emit, add object
        |                         |  (links libLLVM-14; not Fil-C gateable)
        +-----------+-------------+
                    |
                    v
        LLJIT -> JITLink -> /proc/self/maps (ledger reads the kernel)
```

## Code targets

| Path                     | Role                                                               |
| ------------------------ | ------------------------------------------------------------------ |
| `include/jitkit.h`       | the C API: create, add IR, publish symbol, lookup, ledger, destroy |
| `include/jitkit_ir.h`    | `jitkit_add_module`: hand the lane a module built with LLVM-C      |
| `include/jitkit_core.h`  | map parser and ledger arithmetic, no LLVM types                    |
| `include/jitkit_plan.h`  | plan emitter: key set in, IR text out                              |
| `src/jitkit.c`           | the lane                                                           |
| `src/jitkit_ledger.c`    | `/proc/self/maps` parser, footprint arithmetic                     |
| `src/jitkit_plan.c`      | key-match plan emitter                                             |
| `tests/test_ir.c`        | builds two kernels with LLVM-C and runs them                       |
| `tests/test_filc_core.c` | Fil-C gate over the parser, the arithmetic and the emitter         |

## Verification gates

| Gate           | Command          | What it proves                                                                                         |
| -------------- | ---------------- | ------------------------------------------------------------------------------------------------------ |
| lanes          | `make test`      | lifecycle, complex scenarios, optimization levels, IR level, keymatch floor, schema-decode equivalence |
| Fil-C core     | `make test-filc` | the parser, the ledger arithmetic and the emitter pass under Fil-C 0.686                               |
| Fil-C boundary | `make test-filc` | re-measures that Fil-C still cannot link libLLVM; the prose above fails loudly if that changes         |
| memory safety  | `make test-asan` | ASan + UBSan over the lane and the IR gate                                                             |

## Decision log

| Date       | Decision                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| ---------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 2026-12-16 | **Port the lane to C.** A C++ TU in a project whose generators are C forces every consumer to carry a C++ runtime decision, and gives the memory-safety toolchain a reason to skip the code being measured. LLVM's C API covers ORC v2, passes and codegen; nothing was lost.                                                                                                                                                                                                                             |
| 2026-12-16 | **No builder in the lane.** A generator writes IR with LLVM-C directly (typed values, blocks, phis, vector types, parameter attributes are all in `llvm-c/Core.h`), or emits text with an emitter it owns. Adding a wrapper "expression language" would be a second, weaker C.                                                                                                                                                                                                                            |
| 2026-12-16 | **The ledger reads `/proc/self/maps`.** The C API does not expose a custom `JITLinkMemoryManager`, and re-adding C++ just to count pages would defeat the port. Counting anonymous executable pages above a per-lane baseline measures the same event from the kernel's side, which is stronger evidence than a wrapper's self-report. Boundary: the count is process-wide, so two lanes mapping code simultaneously cannot be attributed separately; a lane is created, used and destroyed by one owner. |
| 2026-12-16 | **Fil-C gates the core, not the boundary.** Fil-C rewrites every external call to `pizlonated_<name>`; libLLVM exports no such names and needs libstdc++/libz3/libffi. The gate therefore covers `jitkit_ledger.c`, `jitkit_plan.c` and their tests, and `make test-filc` re-probes the boundary instead of asserting it in prose (recorded: 7 unresolved `pizlonated_` symbols).                                                                                                                         |
| 2026-12-16 | **Zig `cc`, not Zig `c++`.** With no C++ in the tree the release frontend follows, and the archive still links libLLVM at runtime.                                                                                                                                                                                                                                                                                                                                                                        |
