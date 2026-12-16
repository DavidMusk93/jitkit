# Demo

A runnable walkthrough: build the lane, run its gates, then watch it either pay or
not pay depending on the workload. The commands are the ones `make test` executes
and the numbers are a recorded run; the host is named because a different host is a
different measurement.

```text
+---------------------------+
| make LLVM_ROOT=...        |
| build/libjitkit.a         |   C11, llvm-c only
+-------------+-------------+
              |
              v
+---------------------------+     lifecycle, complex, optimization, IR level
| make ... test             |---> keymatch floor 2.0x @ 64 keys
| six gate binaries         |     schema decode: both arms agree
+-------------+-------------+
              |
              v
+---------------------------+
| make ... demo             |
| interpreter vs compiled   |---> six key counts, printed table
+---------------------------+
```

## 1. Build

LLVM 14 only: the lane calls LLVM's C API, and that API moves between majors.

```bash
make LLVM_ROOT=/usr/lib/llvm-14 test
```

```text
cc -O2 -g -std=c11 -DNDEBUG -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
  -Iinclude -isystem /usr/lib/llvm-14/include -c src/jitkit.c -o build/jitkit.o
cc ... -c src/jitkit_ledger.c -o build/jitkit_ledger.o
cc ... -c src/jitkit_plan.c   -o build/jitkit_plan.o
ar rcs build/libjitkit.a build/jitkit.o build/jitkit_ledger.o build/jitkit_plan.o
cc build/test_jitkit.test.o build/libjitkit.a .../libLLVM-14.so -Wl,-rpath,... -o build/jitkit_gates
```

`-DNDEBUG` is not cosmetic. Without it LLVM's headers compile their assertions
into the lane, the measured arm is a library nobody ships, and a floor can fail
because the build was not the shipped configuration. See
[`../feedback/0001-demo-and-toolchains.md`](../feedback/0001-demo-and-toolchains.md).

## 2. Gates

Recorded on this repository's host (Xeon E5-2697 v2, gcc 12.2, LLVM 14.0.6); the
full receipt is [receipts/host-xeon-e5-2697-v2-2026-12-16.md](receipts/host-xeon-e5-2697-v2-2026-12-16.md).

```text
$ ./build/jitkit_gates
jitkit llvm 14.0.6
{"status":"passed","cases":5}

$ ./build/jitkit_complex_gates
jitkit complex gates (llvm 14.0.6)
{"status":"passed","cases":4}

$ ./build/jitkit_opt_gates
jitkit optimization gates (llvm 14.0.6)
{"status":"passed","levels":4,"object_bytes_o0":896,"object_bytes_o3":608}

$ ./build/jitkit_ir_gates
jitkit IR-level gates (llvm 14.0.6)
{"status":"passed","cases":2}

$ ./build/jitkit_keymatch json 64 1000000 2.0
{"keys":64,"operations":1000000,"table_ns_per_op":105.373,"jit_ns_per_op":29.031,
 "kSpeedup":3.630,"object_bytes":3016,"compile_cpu_ns":25316089,
 "mapping_live_after_destroy":0,"sink":56536782}

$ ./build/jitkit_schema_decode demo 0.0 20000
demo generic 27645.1 ns/doc
{"schema_version":1,"operations":20000,"errors":0,"result_digest":"30d22fb1d1b2fd65",
 "metadata":{"arm":"jit","columns":200,"docs":8,"kNsPerDoc":32570.570,
 "object_bytes":35256,"compile_cpu_ns":926429998,"mapping_live_after_destroy":0}}
demo kSpeedup 0.85x (floor 0.00x)
```

Every gate ends with `mapping_live_after_destroy: 0`, read from `/proc/self/maps`
after `LLVMOrcDisposeLLJIT`: teardown is observed, not assumed.

The optimization gate is the one that keeps `opt_level` honest. It compiles the
same module at O0, O1, O2 and O3, runs the reduction at each level, requires the
same answers, and requires O3's object to be smaller and different from O0's.

The IR-level gate is the one that keeps the generator story honest: it builds a
scalar reduction, a four-lane vector add and a host call **with LLVM-C in C**,
hands the module to `jitkit_add_module`, and runs all three. A module that
references an unpublished symbol is still rejected at add time.

## 3. Watch it pay — and watch it not pay

`keymatch` runs one interpreter and one compiled matcher over the identical key
stream, so the only difference is where the dispatch went:

```bash
make LLVM_ROOT=/usr/lib/llvm-14 demo
```

Xeon Platinum 8457C, LLVM 14.0.4, `gcc 8.3.0 -O2`, 2,000,000 operations:

```text
keys=8   table=25.20 ns/op jit=14.97 ns/op kSpeedup=1.68x object_bytes=1208
keys=16  table=42.34 ns/op jit=17.24 ns/op kSpeedup=2.46x object_bytes=1480
keys=32  table=62.56 ns/op jit=23.62 ns/op kSpeedup=2.65x object_bytes=1984
keys=64  table=88.43 ns/op jit=21.94 ns/op kSpeedup=4.03x object_bytes=3016
keys=128 table=161.69 ns/op jit=26.19 ns/op kSpeedup=6.17x object_bytes=5104
keys=256 table=315.93 ns/op jit=37.29 ns/op kSpeedup=8.47x object_bytes=9808
```

| Observation                           | Cause                                                                      |
| ------------------------------------- | -------------------------------------------------------------------------- |
| interpreter cost grows with key count | linear scan: a length compare and a `memcmp` per candidate                 |
| compiled cost is nearly flat          | one chain of immediate length compares, then an immediate 8-byte compare   |
| speedup therefore grows               | 1.68x at 8 keys to 8.47x at 256 keys, on the same stream                   |
| compile cost is real but amortised    | 5.5 ms at 8 keys, 57 ms at 256 keys; break-even is thousands of operations |
| object size is small and bounded      | 1.2 KiB to 9.8 KiB, checked before mapping                                 |

Since `opt_level` exists, the same example can report what the pipeline buys. On
this repository's host, 64 keys and 1,000,000 operations, three runs per level:

| `opt_level` | compiled ns/op | speedup    | object bytes | compile CPU ms |
| ----------- | -------------- | ---------- | ------------ | -------------- |
| 0           | 29.78-85.23    | 3.22-3.70x | 3,016        | 26-86          |
| 3           | 25.81-28.34    | 3.83-4.18x | 3,560        | 37-39          |

Roughly 8-10% on the matcher's own time, for 18% more object bytes. The host is
shared, so run it yourself rather than quoting the range.

The law the table shows: **a JIT pays where the interpreted cost scales with the
plan, and loses where it does not.** `schema_decode` is the second case: on this
host the fused decoder measures 0.80-0.90x against an `-O2` C arm at every
optimization level, with both arms agreeing on the row digest. That is why the
portable suite asserts agreement and `make test-floor` carries the calibrated
1.05x magnitude for the hosts where it was verified (see
[`../feedback/0004-schema-floor-is-per-host.md`](../feedback/0004-schema-floor-is-per-host.md)).

## 4. Toolchains

| Gate                            | Command          | Toolchain                                        |
| ------------------------------- | ---------------- | ------------------------------------------------ |
| lanes, optimization, IR, floors | `make test`      | host `cc` (gcc 12.2 here)                        |
| pure-C core                     | `make test-filc` | Fil-C 0.686                                      |
| LLVM boundary                   | `make test-filc` | re-probes that Fil-C still cannot link `libLLVM` |
| memory safety                   | `make test-asan` | ASan + UBSan                                     |
| release archive                 | `make release`   | Zig's bundled Clang                              |

Fil-C gates `src/jitkit_ledger.c`, `src/jitkit_plan.c` and their test, because
Fil-C rewrites every external call to `pizlonated_<name>` and `libLLVM` exports no
such names. The probe prints the count so the boundary is evidence rather than a
paragraph: recorded here, 7 unresolved `pizlonated_` symbols.
