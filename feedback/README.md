# feedback/

Numbered design notes: one file per decision, proposal, measurement, or rejected
idea, in the order it was written. The convention matches the other members of
this family — a `feedback/NNNN-slug.md` file with front-matter and a fixed
section shape, so a reader can tell at a glance what was decided, on what
evidence, and what is still open.

```text
---
id: "0001"
title: "..."
status: done            # proposal | in-progress | done | rejected
priority: P1 | P2 | P3
area: [wire-format, docs, tools, perf, ...]
created: YYYY-MM-DD
updated: YYYY-MM-DD
target_gain: "..."
compat: "..."
---
```

Sections: **Summary**, **Architecture / Flow**, **Code targets**, **Verification
gates**, **Decision log**. A rejected proposal keeps the same file and flips
`status` to `rejected` with the measurement that killed it in the decision log —
deleting it would lose the reason.

A note is the durable record of *why*; the commit message records *what*.

| #                                              | Title                                                             | Status |
| ---------------------------------------------- | ----------------------------------------------------------------- | ------ |
| [0001](0001-demo-and-toolchains.md)            | Standalone lane: one build, one LLVM, one configuration           | done   |
| [0002](0002-c-only-lane.md)                    | Pure C lane: LLVM C API, no C++ TU, kernel-observed ledger        | done   |
| [0003](0003-optimization-and-ir-level.md)      | An IR level optimizes: target description, pipeline, module entry | done   |
| [0004](0004-schema-floor-is-per-host.md)       | The schema-decode floor is a host claim, not a lane property      | done   |
| [0005](0005-host-target-and-data-pipelines.md) | Complete native targets for specialized data pipelines            | done   |
| [0006](0006-pipeline-ir-helpers.md)            | Shared masked-add, pipeline override and feature query helpers    | done   |
