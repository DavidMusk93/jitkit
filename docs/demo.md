# Demo

A runnable walkthrough: build the lane, run its gates, then watch it either pay or
not pay depending on the workload. Every number below is a recorded run; the
commands are the same ones `ctest`/`make test` executes, so the document cannot
drift from the code without failing the suite.

```text
+-----------------------+
| make LLVM_ROOT=...    |
| build/libjitkit.a     |
+-----------+-----------+
            |
            v
+-----------------------+     lifecycle, complex, rejection
| make ... test         |---> keymatch floor 2.0x @ 64 keys
| five gates            |     schema-decode floor 1.05x @ 200 columns
+-----------+-----------+
            |
            v
+-----------------------+
| make ... demo         |
| interpreter vs JIT    |---> six key counts, printed table
+-----------------------+
```

## 1. Build

LLVM 14 only: the lane uses ORC v2 C++ interfaces that move between majors.

```bash
make LLVM_ROOT=/usr/lib/llvm-14 test
```

```text
g++ -O2 -g -std=c++17 -DNDEBUG -Wall -Wextra -Werror -fPIC \
  -Iinclude -isystem /usr/lib/llvm-14/include -c src/jitkit_engine.cpp -o build/jitkit_engine.o
ar rcs build/libjitkit.a build/jitkit_engine.o
cc -O2 -g -std=c11 -DNDEBUG -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
  -Iinclude -c tests/test_jitkit.c -o build/test_jitkit.test.o
g++ build/test_jitkit.test.o build/libjitkit.a .../libLLVM-14.so -Wl,-rpath,.../lib -o build/jitkit_gates
```

`-DNDEBUG` is not cosmetic. Without it LLVM's headers compile their assertions
into the lane, the measured arm is a library nobody ships, and the schema-decode
floor fails at 1.14x instead of clearing it at 1.36x. See
[`../feedback/0001-demo-and-toolchains.md`](../feedback/0001-demo-and-toolchains.md).

## 2. Gates

```text
$ ./build/jitkit_gates
jitkit llvm 14.0.4
{"status":"passed","cases":5}

$ ./build/jitkit_complex_gates
jitkit complex gates (llvm 14.0.4)
case many_plans
case many_plans done
case isolation
case isolation done
case reject_then_continue
case reject_then_continue done
case compile_ledger_scales
case compile_ledger_scales done
{"status":"passed","cases":4}
```

The five single-lane cases are lifecycle, host symbol, rejection, malformed IR
and arguments; the four complex cases are many plans, isolation,
reject-then-continue and ledger scaling. Both print the LLVM identity they ran
against, because "the gate passed" without the library identity is not evidence.

Two floors follow, and both are assertions rather than reports:

```text
$ ./build/jitkit_keymatch json 64 1000000 2.0
{"keys":64,"operations":1000000,"table_ns_per_op":86.704,"jit_ns_per_op":22.248,
 "kSpeedup":3.897,"object_bytes":3016,"compile_cpu_ns":14138033,
 "mapping_live_after_destroy":0,"sink":56536782}

$ ./build/jitkit_schema_decode demo 1.05 20000
demo generic 19363.6 ns/doc
{"schema_version":1,"operations":20000,"errors":0,"result_digest":"30d22fb1d1b2fd65",
 "metadata":{"arm":"jit","columns":200,"docs":8,"kNsPerDoc":14288.402,
 "object_bytes":35256,"compile_cpu_ns":504976549,"mapping_live_after_destroy":0}}
demo kSpeedup 1.36x (floor 1.05x)
```

That 1.36x is one recorded run, not a constant: repeated runs on this host
measured 1.17x, 1.36x and 1.17x. The spread is why the default floor is 1.05x and
why the recorded value is labelled as a run rather than as a property.

The default floor is 1.05x, not 1.15x. The fused decoder's margin is a property of
the **baseline compiler**, not of the lane: the same gate reports 1.36x with
gcc 8.3 and 1.09x with gcc 11 on the ubuntu-22.04 CI image, because a newer
compiler makes the `-O2` C arm faster. An assertion that travels between
toolchains should assert the premise ("the compiled arm wins"), and the magnitude
belongs in a per-host receipt. `keymatch`'s 2.0x floor is different: the
interpreter's cost is plan-determined, so the ratio travels (4.03x on both hosts).

`mapping_live_after_destroy: 0` is the point of the ledger: teardown is proven,
not assumed. A lane that leaves a mapping behind fails `jitkit_destroy` instead
of leaking quietly.

## 3. Watch it pay — and watch it not pay

`keymatch` runs one interpreter and one compiled matcher over the identical key
stream, so the only difference is where the dispatch went:

```bash
make LLVM_ROOT=/usr/lib/llvm-14 demo
```

```text
keymatch: interpreter vs JIT over the same key set

keys=8   ops=2000000  table=25.20 ns/op jit=14.97 ns/op kSpeedup=1.68x object_bytes=1208 compile_cpu_ms=5.46 mapping_live_after_destroy=0
keys=16  ops=2000000  table=42.34 ns/op jit=17.24 ns/op kSpeedup=2.46x object_bytes=1480 compile_cpu_ms=5.47 mapping_live_after_destroy=0
keys=32  ops=2000000  table=62.56 ns/op jit=23.62 ns/op kSpeedup=2.65x object_bytes=1984 compile_cpu_ms=7.45 mapping_live_after_destroy=0
keys=64  ops=2000000  table=88.43 ns/op jit=21.94 ns/op kSpeedup=4.03x object_bytes=3016 compile_cpu_ms=14.94 mapping_live_after_destroy=0
keys=128 ops=2000000  table=161.69 ns/op jit=26.19 ns/op kSpeedup=6.17x object_bytes=5104 compile_cpu_ms=22.32 mapping_live_after_destroy=0
keys=256 ops=2000000  table=315.93 ns/op jit=37.29 ns/op kSpeedup=8.47x object_bytes=9808 compile_cpu_ms=56.76 mapping_live_after_destroy=0
```


Reading it:

| Observation                           | Cause                                                                    |
| ------------------------------------- | ------------------------------------------------------------------------ |
| interpreter cost grows with key count | linear scan: a length compare and a `memcmp` per candidate               |
| compiled cost is nearly flat          | one chain of immediate length compares, then an immediate 8-byte compare |
| speedup therefore grows               | 1.68x at 8 keys → 8.47x at 256 keys, on the same stream                  |
| compile cost is real but amortised    | 5.5 ms at 8 keys, 57 ms at 256 keys; break-even is thousands of ops      |
| object size is small and bounded      | 1.2 KiB to 9.8 KiB, checked before mapping                               |

The law the table shows: **a JIT pays where the interpreted cost scales with the
plan, and loses where it does not.** `schema_decode` is the second case — the
fused decoder wins 1.36x on 200-column rows, and the same document became a
*regression* when the baseline was an unoptimized build. A lane that compiles a
path the payload never reaches is a correct implementation of a wrong decision.

## 4. Host

| Field      | Value                                                         |
| ---------- | ------------------------------------------------------------- |
| CPU        | Intel Xeon Platinum 8457C, 64 logical CPUs                    |
| LLVM       | 14.0.4                                                        |
| compiler   | `gcc 8.3.0`, `-O2 -g`; C sources compiled as C, linked by C++ |
| assertions | `-DNDEBUG` (see step 1)                                       |

A different host is a different measurement. Rerun `make demo` rather than
comparing this table to one produced elsewhere; the ordering should hold, the
ratios will not.
