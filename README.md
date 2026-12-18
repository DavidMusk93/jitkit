# jitkit

A small, auditable LLVM **ORC v2** lane, in C, for projects that generate code and
want a JIT without re-learning the failure modes each time.

`jitkit` is not an optimiser. It is the envelope around one: it decides what may be
compiled, proves the compiled bytes are what you asked for, runs a declared
optimization pipeline, keeps the mapping ledger, and refuses to leave pages
behind.

| Property           | Value                                                                        |
| ------------------ | ---------------------------------------------------------------------------- |
| Language           | C11 only. No C++ translation unit, no C++ ABI, no wrapper "builder" language |
| LLVM surface       | `llvm-c/` (C API): ORC v2 `LLJIT`, `LLVMRunPasses`, target machine, module   |
| Development gate   | Fil-C 0.686 over every C file that does not call LLVM (`make test-filc`)     |
| Release build      | Zig's bundled Clang (`make release`)                                         |
| Runtime dependency | one `libLLVM-14.so`, rpath'd at link time                                    |

## What it does and does not own

| Owned by jitkit                                               | Left to the caller                               |
| ------------------------------------------------------------- | ------------------------------------------------ |
| ORC v2 `LLJIT` lifecycle, JITLink linking layer               | producing IR: text or a module built with LLVM-C |
| one `LLJIT` per lane, so teardown is one event                | deciding whether a JIT can pay at all            |
| verification before *and* after the optimization pipeline     | symbol names and their ABI                       |
| object size bound and object identity hash                    | measurement and acceptance                       |
| mapping ledger read from `/proc/self/maps`                    | process-level policy                             |
| an explicit symbol surface: nothing resolves unless published | rewards, guards, break-even analysis             |

## Why these choices

| Choice                                                 | Reason                                                                                                                                                                                                                                                                  |
| ------------------------------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| C, calling LLVM's C API                                | the lane and its generators stay one language; there is no C++ runtime decision for a consumer to inherit, and the memory-safety toolchain can gate the code the lane owns                                                                                              |
| no builder in the lane                                 | `llvm-c/Core.h` already has typed values, blocks, phis, vector types and parameter attributes. A wrapper would be a second, weaker C. Generators either build a module with LLVM-C or emit IR text with an emitter they own (`src/jitkit_plan.c` is the worked example) |
| ORC v2 `LLJIT`, not MCJIT                              | the current LLVM design; `RuntimeDyld` is the retired path                                                                                                                                                                                                              |
| one `LLJIT` per lane                                   | a shared instance cannot answer "did teardown release everything"                                                                                                                                                                                                       |
| ledger from `/proc/self/maps`                          | counts anonymous executable pages above the lane's baseline, so it measures the kernel's view rather than a wrapper's self-report. The C API exposes no custom `JITLinkMemoryManager`; re-adding C++ only to count pages would defeat the port                          |
| target triple and data layout attached before any pass | a module parsed from text usually carries neither, and alignment-sensitive vector code is wrong without them                                                                                                                                                            |
| explicit host symbols only                             | a blanket process-symbol search silently widens the ABI the generated code can reach                                                                                                                                                                                    |

## Build

One `Makefile`, one supported LLVM major.

```bash
make LLVM_ROOT=/path/to/llvm test       # all gates
make LLVM_ROOT=/path/to/llvm test-filc  # Fil-C core gate + boundary probe
make LLVM_ROOT=/path/to/llvm test-asan  # ASan + UBSan over the lane
make LLVM_ROOT=/path/to/llvm test-floor # the calibrated schema-decode magnitude
make LLVM_ROOT=/path/to/llvm demo       # the scaling table docs/demo.md walks through
```

`LLVM_ROOT` must contain `include/llvm-c/LLJIT.h` and `lib/libLLVM-14.so`; the
lane does not use `find_package(LLVM)`, because pinned SDKs are often shipped as
headers plus a shared library with no cmake config. A different major is refused:
LLVM's C API moves between releases, so "probably compatible" is a build that
looks fine until the first teardown. The rpath is set at link time, so no
`LD_LIBRARY_PATH` is required.

`-DNDEBUG` is part of the measured configuration. Without it LLVM's headers
compile their assertions into the lane, so a measurement describes a library
nobody ships.

`ci-gate.sh` probes a bounded set of installation roots, runs every gate and
records a receipt:

```bash
JITKIT_REQUIRE_LLVM=1 bash ci-gate.sh .tmp/jitkit
```

A missing installation is written into `jitkit-receipt.json` as a skip, and is a
failure when `JITKIT_REQUIRE_LLVM=1`. A skip that reads like a pass would be a
fake gate.

## Use

For explicit host specialization, detect a `jitkit_target_info` with
`jitkit_target_host`, pass its triple/CPU/features through `jitkit_config`, and
record `jitkit_target_read` after creating the lane. The default CPU remains
`generic`. Target snapshots own their strings and survive teardown. Modern host
feature lists are accepted up to the checked 4,096-byte storage bound; native
target support alone makes no performance claim.

```c
#include "jitkit.h"

jitkit_config config = {.triple = NULL, .cpu = NULL, .features = NULL,
                        .max_object_bytes = 1u << 20, .opt_level = 2};
jitkit_engine *engine = NULL;
char err[512];
if (jitkit_create(&config, &engine, err, sizeof err) != JITKIT_OK) { /* fail closed */ }

jitkit_add_host_symbol(engine, "host_double", (void *)&host_double, err, sizeof err);
jitkit_add_ir(engine, ir_text, strlen(ir_text), err, sizeof err);

void *entry = NULL;
jitkit_lookup(engine, "jit_entry", &entry, err, sizeof err);

jitkit_ledger final_counts = {0};
if (jitkit_destroy(engine, &final_counts, err, sizeof err) != JITKIT_OK) {
    /* a leak: the message names how many pages survived */
}
```

### Generating IR: two ways, both C

| Input       | Entry point                         | When                                                                                                       |
| ----------- | ----------------------------------- | ---------------------------------------------------------------------------------------------------------- |
| IR text     | `jitkit_add_ir`                     | an emitter writes the text; `src/jitkit_plan.c` shows the key-match plan                                   |
| LLVM module | `jitkit_add_module` (`jitkit_ir.h`) | the generator builds the module with `llvm-c/Core.h` directly, with vectors, phis and parameter attributes |

Neither path has a lane-specific builder. `tests/test_ir.c` builds a scalar
reduction, a four-lane vector add and a frozen-passthru masked vector add with
LLVM-C in ordinary C, hands the module over, and runs all three.

Three measured adaptation helpers live in the lane itself:

- `jitkit_ir_masked_add(builder, mask, acc, atom)` emits
  `select(mask, acc + atom, freeze(acc))`. The `freeze` passthru prevents O3's
  InstCombine from turning a single merge-masked vector add into a masked
  materialization plus an unconditional add.
- `jitkit_config.pipeline` overrides the pass pipeline string (bounded, non-empty).
  `NULL` keeps the `opt_level` default; non-`NULL` still runs after verification
  and before the post-pass verify, size bound, object hash and ledger.
- `jitkit_target_has_feature(&target, "avx512f")` reads the effective target
  snapshot so a generator can specialize by an explicit, receiptable feature
  decision rather than hard-coding host probing.

### Semantics worth knowing before you measure

- **LLJIT materialises lazily.** Adding an object queues it; the code pages appear
  at the first lookup. A ledger read between `add` and `lookup` legitimately shows
  zero, and that is not a leak.
- **`jitkit_destroy` fails on a leak.** `JITKIT_OK` means no anonymous executable
  pages were left above the lane's baseline; the final ledger reports what
  teardown saw.
- **`max_object_bytes` rejects before mapping.** The rejection status is
  `JITKIT_REJECTED` and nothing is counted as generated.
- **`opt_level` runs the module pipeline.** 0 keeps the IR as written, 1-3 run
  `default<O1|O2|O3>`. `config.pipeline` optionally replaces that default with an
  explicit bounded pipeline string; `NULL` preserves the level default. The module
  always receives the engine's triple and data layout first and is verified again
  afterwards. The level or explicit pipeline is part of the measured
  configuration: record it next to the object hash.
- **Only published symbols resolve.** A declaration without a definition that the
  module uses returns `JITKIT_REJECTED` at add time, because a failed lookup would
  leave the lane in a state LLVM cannot tear down safely.

## Where a JIT wins: `examples/keymatch.c`

The lane ships one workload on purpose, and it is the opposite of the jparser
experiment. `keymatch` matches a key stream against a key set:

| Arm         | Mechanism                                                                                               |
| ----------- | ------------------------------------------------------------------------------------------------------- |
| interpreter | linear scan: length compare, then `memcmp`, per candidate                                               |
| compiled    | one function per key set: length dispatch, then an 8-byte immediate compare against a hoisted head load |

Recorded run (`make demo`), 2,000,000 operations, 90% hits, same stream for both
arms, Xeon Platinum 8457C, LLVM 14.0.4, `gcc 8.3.0 -O2`:

| Keys | interpreter ns/op | compiled ns/op | speedup | object bytes |
| ---: | ----------------: | -------------: | ------: | -----------: |
| 8    | 25.20             | 14.97          | 1.68x   | 1,208        |
| 16   | 42.34             | 17.24          | 2.46x   | 1,480        |
| 32   | 62.56             | 23.62          | 2.65x   | 1,984        |
| 64   | 88.43             | 21.94          | 4.03x   | 3,016        |
| 128  | 161.69            | 26.19          | 6.17x   | 5,104        |
| 256  | 315.93            | 37.29          | 8.47x   | 9,808        |

The law the table shows: **the interpreter's cost grows with the plan, the
compiled matcher's does not**, so the speedup grows with the key count, while
compile cost is amortised after roughly (compile time / saved time per operation)
operations. The walkthrough that produces this table is [docs/demo.md](docs/demo.md);
this repository's own host is a different measurement and is recorded in
[docs/receipts/](docs/receipts/).

## Gates shipped with the lane

| Gate                   | Case                                                                                                                                                                          |
| ---------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `jitkit_gates`         | one lane: lifecycle, lazy mapping, teardown to zero, rejection, malformed IR, arguments                                                                                       |
| `jitkit_complex_gates` | 24 compile-and-destroy rounds with a zero ledger each time; two engines isolated; a rejected object does not poison the lane; compile CPU and object size scale with the code |
| `jitkit_opt_gates`     | levels 0-3 compute the same reduction; O3 removes dead code and emits a smaller, different object than O0                                                                     |
| `jitkit_ir_gates`      | a module built with LLVM-C: scalar reduction, four-lane vector add, host call, and an unpublished symbol still rejected                                                       |
| `jitkit_keymatch`      | the compiled matcher must beat the interpreter by a declared floor (2.0x at 64 keys)                                                                                          |
| `jitkit_schema_decode` | the fused decoder must agree with the generic arm row for row; the calibrated magnitude lives in `make test-floor`                                                            |
| `test-filc`            | the map parser, the ledger arithmetic and the plan emitter pass under Fil-C 0.686, and the LLVM boundary is re-measured                                                       |
| `test-asan`            | ASan + UBSan over the lane and the IR gate                                                                                                                                    |

Four failures these gates found while being written are worth knowing, because
each would have passed a "does it run" check:

| Symptom                                           | Cause                                                                                                                                          |
| ------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- |
| module verification failed with a duplicate label | label namespaces collided: `n<key index>` and `n<length>` can be the same string                                                               |
| object only 776 bytes for 600 operations          | the chain was dead code; live work must be returned or chained through an opaque host call                                                     |
| segfault while destroying a lane                  | a lookup that failed to materialise left the lane in a state LLVM 14 cannot tear down; the lane now rejects unpublished references at add time |
| Fil-C could not link the old C++ lane             | irrelevant now for the core, and still true for the LLVM boundary: `make test-filc` re-probes it rather than trusting prose                    |

## Before using it for a decision

Decide with a measurement of the **target corpus**, not with the table above: the
question is what share of the profile is dispatch you could compile away. A lane
that compiles a path the payload never reaches is a correct implementation of a
wrong decision. `examples/schema_decode.c` exists for exactly that reason, and on
some hosts it reports the compiled arm losing; the sign of the result is the
point, so the portable gate asserts agreement and the calibrated floor is a
separate, per-host run.

## Feedback notes

`feedback/` holds one note per decision, measurement or rejected idea, with the
evidence that produced it. A rejected proposal keeps its file and flips `status`
to `rejected` in the decision log. The durable record of *why* lives there; the
commit message records *what*.
