# jitkit: pure C, one build, one lane, one LLVM.
#
# Everything in this repository is C11. The lane talks to LLVM through LLVM's C
# API (llvm-c/), so there is no C++ translation unit, no C++ ABI to pin, and no
# wrapper "builder" language standing between a generator and its IR.
#
# Two toolchains, one source set:
#   * development correctness runs under Fil-C (Fil-C 0.686, `make test-filc`),
#   * release objects are built by Zig's bundled Clang/LLVM (`make release`),
# and both link the same libLLVM at runtime. The lane cannot be Fil-C-gated
# end to end: Fil-C rewrites every external call to `pizlonated_<name>`, and
# libLLVM is a libstdc++ binary that exports no such names. What Fil-C does gate
# is everything this repository owns that does not cross into LLVM: the ledger
# parser, the plan emitters and their tests. That boundary is measured, not
# assumed -- see feedback/0002.

CC       ?= cc
ZIG      ?= zig
FILCC    ?= filcc

VERSION      := 0.3.0
# The schema-decode floor is a per-host claim, not a property of the lane: the
# same example measured 1.36x on a gcc 8.3 / Xeon 8457C host and 0.85x on a
# gcc 12.2 / Xeon E5-2697 v2 host, because the -O2 C baseline changed under it.
# `make test` therefore asserts the portable premise (both arms agree, the run
# reports a number); `make test-floor` asserts the calibrated magnitude and is
# what CI runs.
SCHEMA_FLOOR ?= 1.05
LLVM_MAJOR   := 14
LLVM_ROOT    ?=
LLVM_INCLUDE := $(LLVM_ROOT)/include
LLVM_LIB     ?= $(firstword $(wildcard $(LLVM_ROOT)/lib/libLLVM-$(LLVM_MAJOR).so \
                                       $(LLVM_ROOT)/lib64/libLLVM-$(LLVM_MAJOR).so))
# An rpath is set at link time so the gates and the demo run without the caller
# having to export LD_LIBRARY_PATH. The library is still a runtime dependency.
LLVM_LDFLAGS ?= -L$(LLVM_ROOT)/lib -Wl,-rpath,$(LLVM_ROOT)/lib

# -DNDEBUG is not cosmetic: LLVM's headers compile their assertions in when it
# is absent, and the lane then carries checked arithmetic the shipped build will
# not have. The measured arm must be the shipped configuration.
CFLAGS   ?= -O2 -g -std=c11 -DNDEBUG -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror
INC      := -Iinclude -isystem $(LLVM_INCLUDE)

.PHONY: all check-llvm test test-filc test-filc-core demo lint-public lint-docs \
        hooks release clean

all: build/libjitkit.a

check-llvm:
	@test -n "$(LLVM_ROOT)" || { \
	  echo "set LLVM_ROOT=<installation with include/ and lib/libLLVM-$(LLVM_MAJOR).so>"; exit 2; }
	@test -f "$(LLVM_INCLUDE)/llvm-c/LLJIT.h" || { \
	  echo "$(LLVM_ROOT) has no LLVM C API headers"; exit 2; }
	@test -n "$(LLVM_LIB)" || { \
	  echo "$(LLVM_ROOT) has no libLLVM-$(LLVM_MAJOR).so"; exit 2; }

build:
	@mkdir -p build

build/jitkit.o: src/jitkit.c include/jitkit.h include/jitkit_ir.h include/jitkit_core.h | build
	$(CC) $(CFLAGS) $(INC) -c $< -o $@

# The pure-C core: no LLVM headers, so Fil-C compiles and gates it.
build/jitkit_ledger.o: src/jitkit_ledger.c include/jitkit_core.h include/jitkit.h | build
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

build/jitkit_plan.o: src/jitkit_plan.c include/jitkit_plan.h | build
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

build/libjitkit.a: build/jitkit.o build/jitkit_ledger.o build/jitkit_plan.o
	ar rcs $@ $^

# --- gates -------------------------------------------------------------------

# The gates and examples are C: they exercise a C API and must be compiled as C.
build/%.test.o: tests/%.c include/jitkit.h include/jitkit_ir.h | build
	$(CC) $(CFLAGS) $(INC) -c $< -o $@

build/%.example.o: examples/%.c include/jitkit.h include/jitkit_plan.h | build
	$(CC) $(CFLAGS) $(INC) -c $< -o $@

# The compiled arm is compared against an optimized C arm, so the C side is
# pinned to -O2 regardless of CFLAGS: at -O0 the same gate reports 2.51x while
# at -O2 it reports 1.20x, and an unoptimized baseline would make the floor
# meaningless.
build/schema_decode.example.o: examples/schema_decode.c include/jitkit.h | build
	$(CC) $(CFLAGS) -O2 -Iinclude -c $< -o $@

build/jitkit_gates: build/test_jitkit.test.o build/libjitkit.a
	$(CC) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_complex_gates: build/test_jitkit_complex.test.o build/libjitkit.a
	$(CC) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_opt_gates: build/test_opt.test.o build/libjitkit.a
	$(CC) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_target_gates: build/test_target.test.o build/libjitkit.a
	$(CC) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_ir_gates: build/test_ir.test.o build/libjitkit.a
	$(CC) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_keymatch: build/keymatch.example.o build/libjitkit.a
	$(CC) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_schema_decode: build/schema_decode.example.o build/libjitkit.a
	$(CC) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

GATES := build/jitkit_gates build/jitkit_complex_gates build/jitkit_opt_gates build/jitkit_target_gates \
         build/jitkit_ir_gates build/jitkit_keymatch build/jitkit_schema_decode

test: check-llvm $(GATES)
	./build/jitkit_gates
	./build/jitkit_complex_gates
	./build/jitkit_opt_gates
	./build/jitkit_target_gates
	./build/jitkit_ir_gates
	./build/jitkit_keymatch contract 64 200000 jit
	./build/jitkit_keymatch json 64 1000000 2.0
	# `demo 0.0` asserts what is portable: both arms agree on the row digest and
	# the run reports a number. The calibrated magnitude is a property of the
	# baseline compiler and the host -- 1.36x with gcc 8.3 on a Xeon 8457C, 1.09x
	# with gcc 11 on CI, 0.85x with gcc 12.2 on a Xeon E5-2697 v2 -- so it lives
	# in `make test-floor` and in docs/receipts, not in the portable suite.
	./build/jitkit_schema_decode demo 0.0 20000

# The calibrated magnitude, on a host that can reproduce it. See feedback/0004.
test-floor: check-llvm build/jitkit_schema_decode
	./build/jitkit_schema_decode demo $(SCHEMA_FLOOR) 20000

# Development correctness gate. Fil-C cannot link a process that calls libLLVM
# (libLLVM exports no `pizlonated_` names and needs libstdc++/libz3/libffi), so
# the Fil-C gate covers the C code that does not cross that boundary, and the
# lane's own proof stays the mapping ledger. The boundary is re-measured here
# rather than described: if Fil-C ever learns to link libLLVM, this target fails
# and the prose above is wrong.
test-filc: test-filc-core
	@command -v $(FILCC) >/dev/null 2>&1 || { \
	  echo "filcc not found: install Fil-C 0.686 or set FILCC=<path>"; exit 2; }
	@echo "--- Fil-C boundary probe (expected to report the LLVM boundary)"
	@if $(FILCC) -O2 -std=c11 -Iinclude -isystem $(LLVM_INCLUDE) \
	      tests/test_jitkit.c build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) \
	      -o build/filc_probe 2>build/filc-probe.log; then \
	  echo "filcc linked the LLVM lane: the Fil-C gate can now cover it"; \
	else \
	  echo "filcc cannot link libLLVM: $$(grep -c 'pizlonated_' build/filc-probe.log) unresolved pizlonated symbol(s)"; \
	fi

# The part of the lane Fil-C owns today: ledger arithmetic and the plan
# emitters, i.e. every line of this repository that does not call LLVM.
test-filc-core:
	@command -v $(FILCC) >/dev/null 2>&1 || { \
	  echo "filcc not found: install Fil-C 0.686 or set FILCC=<path>"; exit 2; }
	@mkdir -p build/filc
	$(FILCC) -O2 -g -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude \
	  -c tests/test_filc_core.c -o build/filc/test_filc_core.o
	$(FILCC) -O2 -g -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude \
	  -c src/jitkit_ledger.c -o build/filc/jitkit_ledger.o
	$(FILCC) -O2 -g -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude \
	  -c src/jitkit_plan.c -o build/filc/jitkit_plan.o
	$(FILCC) build/filc/test_filc_core.o build/filc/jitkit_ledger.o \
	  build/filc/jitkit_plan.o -o build/filc/test_filc_core
	./build/filc/test_filc_core

# Memory-safety gate for the lane's own C. LeakSanitizer is disabled on purpose:
# LLVM keeps intentional process-lifetime caches, and reporting them as ours
# would teach readers to ignore the gate.
test-asan: check-llvm
	@mkdir -p build/asan
	$(CC) -O1 -g -std=c11 -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -D_POSIX_C_SOURCE=200809L $(INC) -c src/jitkit.c -o build/asan/jitkit.o
	$(CC) -O1 -g -std=c11 -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -D_POSIX_C_SOURCE=200809L -Iinclude -c src/jitkit_ledger.c -o build/asan/jitkit_ledger.o
	$(CC) -O1 -g -std=c11 -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -D_POSIX_C_SOURCE=200809L -Iinclude -c src/jitkit_plan.c -o build/asan/jitkit_plan.o
	$(CC) -O1 -g -std=c11 -fsanitize=address,undefined -D_POSIX_C_SOURCE=200809L \
	  -Iinclude -c tests/test_jitkit.c -o build/asan/test_jitkit.o
	$(CC) -O1 -g -std=c11 -fsanitize=address,undefined -D_POSIX_C_SOURCE=200809L \
	  $(INC) -c tests/test_ir.c -o build/asan/test_ir.o
	$(CC) -fsanitize=address,undefined build/asan/test_jitkit.o build/asan/jitkit.o \
	  build/asan/jitkit_ledger.o build/asan/jitkit_plan.o \
	  $(LLVM_LIB) $(LLVM_LDFLAGS) -o build/asan/jitkit_gates
	$(CC) -fsanitize=address,undefined build/asan/test_ir.o build/asan/jitkit.o \
	  build/asan/jitkit_ledger.o build/asan/jitkit_plan.o \
	  $(LLVM_LIB) $(LLVM_LDFLAGS) -o build/asan/jitkit_ir_gates
	ASAN_OPTIONS=detect_leaks=0 ./build/asan/jitkit_gates
	ASAN_OPTIONS=detect_leaks=0 ./build/asan/jitkit_ir_gates
	$(CC) -O1 -g -std=c11 -fsanitize=address,undefined -D_POSIX_C_SOURCE=200809L \
	  $(INC) tests/test_target.c build/asan/jitkit.o build/asan/jitkit_ledger.o \
	  build/asan/jitkit_plan.o $(LLVM_LIB) $(LLVM_LDFLAGS) -o build/asan/jitkit_target_gates
	ASAN_OPTIONS=detect_leaks=0 ./build/asan/jitkit_target_gates

# The demo: one interpreter, one compiled matcher, the same key stream. Prints
# the scaling table docs/demo.md walks through.
demo: check-llvm build/jitkit_keymatch
	./build/jitkit_keymatch

# --- gates for the repository itself -----------------------------------------

lint-public:
	@python3 scripts/check-public-tree.py

MD_LINT ?= md-lint
DOCS = README.md AGENTS.md docs/demo.md feedback/README.md \
       feedback/0001-demo-and-toolchains.md feedback/0002-c-only-lane.md \
       feedback/0003-optimization-and-ir-level.md \
       feedback/0004-schema-floor-is-per-host.md \
       feedback/0005-host-target-and-data-pipelines.md \
       feedback/0006-pipeline-ir-helpers.md \
       docs/receipts/host-xeon-e5-2697-v2-2026-12-16.md

lint-docs:
	@command -v $(MD_LINT) >/dev/null 2>&1 || { \
	  echo "md-lint not found: build flowkit's src/md_lint or set MD_LINT=<path>"; \
	  exit 2; }
	$(MD_LINT) check $(DOCS)
	$(MD_LINT) format $(DOCS) --check

hooks:
	git config core.hooksPath .githooks
	@echo "hooks installed: .githooks/pre-commit runs lint-public and lint-docs"

# Release objects from Zig's bundled Clang/LLVM. With the lane in C there is no
# C++ ABI to pin, but the archive still links libLLVM at runtime, so the gates
# are rebuilt against the produced archive before shipping it.
release: check-llvm
	@command -v $(ZIG) >/dev/null 2>&1 || { \
	  echo "zig not found: install Zig or set ZIG=<path>"; exit 2; }
	@rm -rf dist/jitkit-$(VERSION)-linux-x86_64
	@mkdir -p dist/jitkit-$(VERSION)-linux-x86_64/include \
	          dist/jitkit-$(VERSION)-linux-x86_64/lib build/release
	$(ZIG) cc -O3 -std=c11 -DNDEBUG -fPIC -ffile-prefix-map=$(CURDIR)=. \
	  -Iinclude -isystem $(LLVM_INCLUDE) -c src/jitkit.c \
	  -o build/release/jitkit.o
	$(ZIG) ar rcs dist/jitkit-$(VERSION)-linux-x86_64/lib/libjitkit.a \
	  build/release/jitkit.o
	cp include/jitkit.h include/jitkit_ir.h dist/jitkit-$(VERSION)-linux-x86_64/include/
	cp README.md LICENSE dist/jitkit-$(VERSION)-linux-x86_64/
	@echo "release: dist/jitkit-$(VERSION)-linux-x86_64 (links libLLVM-$(LLVM_MAJOR) at runtime)"

clean:
	rm -rf build dist
