---
id: "0005"
title: "Expose complete host targets for data pipeline specialization"
status: done
priority: P0
area: [target, api, measurement]
created: 2026-12-17
updated: 2026-12-17
target_gain: "Enable explicit physical-CPU specialization and reproducible target receipts"
compat: "Existing NULL CPU/features keep generic/empty semantics; native compilation is opt-in."
---

## Summary

ai-gen needs to specialize a data pipeline by schema, representation, plan and
CPU. The old lane supports explicit CPU/features but bounds features at 256
bytes and cannot report the effective target. On the physical Xeon Platinum
8336C, LLVM 14 detects `icelake-server` and **723 feature bytes**. Supplying that
real host description to the old lane returns `JITKIT_INVALID_ARGUMENT` with
`target feature string is too long`.

`jitkit_target_host` now detects a complete bounded description, and
`jitkit_target_read` returns an owned snapshot of the effective description.
Features are bounded at 4,096 bytes; oversized input still fails rather than
truncating. CPU names have a matching explicit bound. Both target machines use
the same description, and the snapshot survives teardown and changes to caller
config storage. Generic behavior remains compatible.

This is a capability correction, not a speedup claim. ai-gen will separately
measure pipeline fusion and native-target specialization. Fixed-schema decode,
filter, expression and aggregation composition belongs to ai-gen; jitkit keeps
the verified LLVM-C module boundary rather than introducing another IR language.

## Architecture

```text
graph: flat
[host CPU and features] -> [bounded owned target description]
                                      |
                           explicit config selection
                                      |
                                      v
                         [pass and codegen target machines]
                                      |
                                      v
                       [effective target snapshot for receipt]
                                      |
                                      v
                             [compiled data pipeline]
```

## Code targets

| Target              | Change                                                                        |
| ------------------- | ----------------------------------------------------------------------------- |
| include/jitkit.h    | Pure-C target snapshot and explicit host/effective-target APIs                |
| src/jitkit.c        | Complete feature storage, CPU bound and owned target identity                 |
| tests/test_target.c | Real-host and generic execution, caller mutation, teardown and invalid bounds |
| Makefile            | Add native target gates to portable and sanitizer suites                      |

## Verification gates

The old-host rejection is reproduced before changing the lane. Real-host and
generic generated code both return expected results. Effective descriptions
match the configured target after caller storage is overwritten, snapshots
remain valid after teardown, and `mapping_live` is zero. Null arguments and
oversized CPU/features fail cleanly. Full native, ASAN/UBSAN and Fil-C core plus
the LLVM-boundary probe are required before commit, along with code-lint,
Markdown and public-tree checks.

The 723-byte host description is an observation of this machine, not a portable
test floor. CPU feature admission does not prove optimal vectorization, complete
pipeline utilization or energy efficiency. Those need generated kernels and
paired runtime evidence.

## Decision log

| Observation                                  | Decision                                                       |
| -------------------------------------------- | -------------------------------------------------------------- |
| Real detected host features exceed 256 bytes | Expand bounded storage and expose detection without truncation |
| Existing callers use NULL CPU/features       | Keep generic default and opt in explicitly                     |
| ai-gen needs reproducible CPU configuration  | Copy the effective target into receipts                        |
| Query pipeline fusion is still untested      | Measure encoded Q6 decode/filter/aggregate in ai-gen next      |
