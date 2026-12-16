# jitkit

A small, auditable LLVM **ORC v2** lane, for projects that want a JIT without
re-learning the failure modes each time.

`jitkit` is not an optimiser. It is the envelope around one: it decides what may be
compiled, proves the compiled bytes are what you asked for, keeps the mapping
ledger, and refuses to leave pages behind.

## What it does and does not own

| Owned by jitkit                                               | Left to the caller                    |
| ------------------------------------------------------------- | ------------------------------------- |
| ORC v2 `LLJIT` lifecycle, JITLink linking layer               | producing LLVM IR (or an object)      |
| one `JITDylib` per lane, so teardown is provable              | deciding whether a JIT can pay at all |
| module verification before anything is mapped                 | symbol names and their ABI            |
| object size bound and object identity hash                    | measurement and acceptance            |
| mapping ledger, and a hard failure if teardown leaks          | process-level policy                  |
| an explicit symbol surface: nothing resolves unless published | rewards, guards, break-even analysis  |

## Why these choices

| Choice                                                                                                                  | Reason                                                                                                                                      |
| ----------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------- |
| ORC v2 `LLJIT`, not MCJIT                                                                                               | the current LLVM design; `RuntimeDyld` is the retired path and exposes no ledger                                                            |
| JITLink with LLVM's in-process memory manager, wrapped rather than re-implemented                                       | W^X is LLVM's job; duplicating the page mapper adds risk and no evidence. The wrapper only observes, so `destroy` can *prove* zero mappings |
| one `JITDylib` per lane                                                                                                 | a shared dylib cannot answer "did teardown release everything"                                                                              |
| object emitted by the caller's target machine description                                                               | the JIT arm stays comparable with a static arm built from the same description                                                              |
| explicit host symbols only                                                                                              | a blanket process-symbol search silently widens the ABI the generated code can reach                                                        |
| `-Wno-error=unused-parameter` and `-Wno-error=redundant-move` on this target only, each only when the compiler knows it | LLVM's assertion-enabled headers emit those inside the including translation unit; the rest of the project keeps `-Werror`                  |

## Build

One `Makefile`, one supported LLVM major.

```bash
make LLVM_ROOT=/path/to/llvm          # build/libjitkit.a
make LLVM_ROOT=/path/to/llvm test     # lifecycle, complex, keymatch, schema floors
make LLVM_ROOT=/path/to/llvm demo     # the scaling table docs/demo.md walks through
```

`LLVM_ROOT` must contain `include/llvm/ExecutionEngine/Orc/LLJIT.h` and
`lib/libLLVM-14.so`; the lane does not use `find_package(LLVM)`, because pinned
SDKs are often shipped as headers plus a shared library with no cmake config. A
different major is refused: ORC's C++ interfaces move between releases, so
"probably compatible" is a build that looks fine until the first teardown. The
rpath is set at link time, so no `LD_LIBRARY_PATH` is required.

`ci-gate.sh` probes a bounded set of installation roots and records a receipt:

```bash
JITKIT_REQUIRE_LLVM=1 bash ci-gate.sh .tmp/jitkit
```

A missing installation is written into `jitkit-receipt.json` as a skip, and is a
failure when `JITKIT_REQUIRE_LLVM=1`. A skip that reads like a pass would be a
fake gate.

`-DNDEBUG` is part of the measured configuration. Without it LLVM's headers
compile their assertions into the lane, so a measurement describes a library
nobody ships — see `feedback/0001`.

`JITKIT_LLVM_ROOT` must contain `include/llvm/ExecutionEngine/Orc/LLJIT.h` and
`lib/libLLVM*.so`. The lane does not use `find_package(LLVM)`: pinned SDKs are
often shipped as headers plus a shared library with no cmake config.

Verified against LLVM 14.0.4. Other versions move the C++ interfaces; re-probe
rather than assume.

## Use

```c
#include "jitkit.h"

jitkit_config config = {.triple = "x86_64-unknown-linux-gnu", .cpu = "x86-64-v3",
                        .features = "+avx2", .max_object_bytes = 1 << 20};
jitkit_engine *engine = NULL;
char err[512];
if (jitkit_create(&config, &engine, err, sizeof err) != JITKIT_OK) { /* fail closed */ }

jitkit_add_host_symbol(engine, "host_double", (void *)&host_double, err, sizeof err);
jitkit_add_ir(engine, ir_text, strlen(ir_text), err, sizeof err);

void *entry = NULL;
jitkit_lookup(engine, "jit_entry", &entry, err, sizeof err);

jitkit_ledger final_counts = {0};
if (jitkit_destroy(engine, &final_counts, err, sizeof err) != JITKIT_OK) {
    /* a leak: the message names how many allocations survived */
}
```

### Semantics worth knowing before you measure

- **LLJIT materialises lazily.** Adding an object queues it; the mapping appears at
  the first lookup. A ledger read between `add` and `lookup` legitimately shows
  zero mappings, and that is not a leak.
- **`jitkit_destroy` fails on a leak.** `JITKIT_OK` means mappings and bytes both
  returned to zero; the final ledger reports what teardown saw.
- **`max_object_bytes` rejects before mapping.** The rejection status is
  `JITKIT_REJECTED` and nothing is counted as generated.
- **Only published symbols resolve.** A declaration without a definition returns
  `JITKIT_NOT_FOUND` instead of quietly binding to something in the process.


## Where a JIT wins: `examples/keymatch.c`

The lane ships one workload on purpose, and it is the opposite of the jparser
experiment. `keymatch` matches a key stream against a key set:

| Arm         | Mechanism                                                                                                        |
| ----------- | ---------------------------------------------------------------------------------------------------------------- |
| interpreter | linear scan: length compare, then `memcmp`, per candidate                                                        |
| JIT         | one compiled function per key set: length dispatch, then an 8-byte immediate compare against a hoisted head load |

Recorded run (`make demo`), 2,000,000 operations, 90% hits, same stream for both
arms, LLVM 14.0.4, `gcc 8.3.0 -O2`, Xeon Platinum 8457C:

| Keys | interpreter ns/op | JIT ns/op | speedup | object bytes |
| ---: | ----------------: | --------: | ------: | -----------: |
| 8    | 25.20             | 14.97     | 1.68x   | 1,208        |
| 16   | 42.34             | 17.24     | 2.46x   | 1,480        |
| 32   | 62.56             | 23.62     | 2.65x   | 1,984        |
| 64   | 88.43             | 21.94     | 4.03x   | 3,016        |
| 128  | 161.69            | 26.19     | 6.17x   | 5,104        |
| 256  | 315.93            | 37.29     | 8.47x   | 9,808        |

The compiler spent 5-57 ms per plan and every teardown returned to zero mappings.
The law the table shows: **the interpreter's cost grows with the plan, the compiled
matcher's does not**, so the speedup grows with the key count. Compile cost is
amortised after roughly (compile time / saved time per op) operations -- at 256
keys and 57 ms of compile, tens of thousands of operations, which is why the
break-even is a property of the workload and not of the lane.

The walkthrough that produces this table, including the gates and the two floors,
is [docs/demo.md](docs/demo.md). A different host is a different measurement:
rerun it instead of comparing across machines.

This is what "a JIT earns its keep" looks like, and it is why the answer for
jparser was the opposite: there the matcher was already two instructions, the
payload had no stable shape, and the contract produced no per-field work to fuse.

## Complex-scenario gates

| Gate                   | What it proves                                                                                                                                                                                                   |
| ---------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `jitkit_gates`         | one lane: lifecycle, lazy mapping, teardown to zero, rejection, malformed IR, arguments                                                                                                                          |
| `jitkit_complex_gates` | 24 compile-and-destroy rounds with a zero ledger each time; two engines isolated by their own symbol tables; a rejected object does not poison the lane; compile CPU and object size scale with the emitted code |
| `jitkit_keymatch_wins` | the compiled matcher must beat the interpreter by a declared floor (2.0x at 64 keys) or the test fails                                                                                                           |

Two failures these gates found while being written are worth knowing, because both
would have passed a "does it run" check:

| Symptom                                           | Cause                                                                                                                                                                                                        |
| ------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| module verification failed with a duplicate label | label namespaces collided: `n<key index>` and `n<length>` can be the same string                                                                                                                             |
| object only 776 bytes for 600 operations          | the chain was dead code, and constant multiply chains fold into a power; live work must be returned or chained through an opaque host call                                                                   |
| segfault while destroying a lane                  | a lookup that failed to materialise left the JITDylib in a state LLVM 14 cannot tear down. The lane now **rejects at add time** any referenced symbol that was never published, so that state is unreachable |

## Gates shipped with the lane

| Gate            | Case                                                                               |
| --------------- | ---------------------------------------------------------------------------------- |
| lifecycle       | generated function returns its constant; lazy mapping; teardown to zero            |
| host symbol     | generated code calls a published host function; unpublished symbol is unresolvable |
| rejection       | an object over the declared bound is refused before mapping, and maps nothing      |
| malformed input | invalid IR fails closed with a reason                                              |
| arguments       | null engine and null out-pointer are refused; build identity is reported           |

## Demo

[`docs/demo.md`](docs/demo.md) is a runnable walkthrough: build the lane against
an LLVM installation, run `jitkit_gates`, then run `keymatch` and read the scaling
table it prints. Every number in that document is a recorded run, and the same
commands are what `ctest` executes.

## Before using it for a decision

Decide with a measurement of the **target corpus**, not with the table above: the
question is what share of the profile is dispatch you could compile away. A lane
that compiles a path the payload never reaches is a correct implementation of a
wrong decision. `examples/schema_decode.c` exists for exactly that reason: it
reports the fused compiled arm against an optimized C arm on the same documents,
so the sign of the result is observable rather than argued.

## Adopting it elsewhere

1. Keep the C API; supply IR from the calling project.
2. Reuse the ledger as-is; a second accounting scheme defeats the point.
3. Publish the host functions the generated code needs, one by one, and keep that
   list in the project's documentation.
4. Add the five gates above to the adopting project's CI before enabling the lane
   in a benchmark.
