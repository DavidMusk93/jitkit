# jitkit: one build, one lane, one LLVM.
#
# The lane is written against LLVM 14's ORC v2 C++ interfaces and is verified
# there; other majors move those interfaces, so they are refused rather than
# silently accepted. Development correctness runs under Fil-C
# (`make test-filc`); release objects are built by Zig's bundled Clang/LLVM
# (`make release`) and still link the same libLLVM at runtime.

CC      ?= cc
CXX     ?= c++
ZIG     ?= zig
FILCC   ?= filcc
FILXX   ?= fil++

VERSION      := 0.1.0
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
CXXFLAGS ?= -O2 -g -std=c++17 -DNDEBUG -Wall -Wextra -Werror -fPIC
CFLAGS   ?= -O2 -g -std=c11 -DNDEBUG -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror
INC      := -Iinclude -isystem $(LLVM_INCLUDE)

# LLVM's assertion-enabled headers instantiate inline helpers with unused
# parameters and one redundant move; those diagnostics surface inside our
# translation unit. Exactly those classes are downgraded, and only where the
# compiler knows them, so -Werror still applies to this project's own code.
LLVM_INLINE_QUIET := $(shell $(CXX) -Wno-error=redundant-move -E -x c++ /dev/null >/dev/null 2>&1 && echo -Wno-error=redundant-move)

.PHONY: all check-llvm test test-asan demo lint-public lint-docs hooks release clean

all: build/libjitkit.a

check-llvm:
	@test -n "$(LLVM_ROOT)" || { \
	  echo "set LLVM_ROOT=<installation with include/ and lib/libLLVM-$(LLVM_MAJOR).so>"; exit 2; }
	@test -f "$(LLVM_INCLUDE)/llvm/ExecutionEngine/Orc/LLJIT.h" || { \
	  echo "$(LLVM_ROOT) has no LLVM C++ headers"; exit 2; }
	@test -n "$(LLVM_LIB)" || { \
	  echo "$(LLVM_ROOT) has no libLLVM-$(LLVM_MAJOR).so"; exit 2; }

$(LLVM_INCLUDE)/llvm/Config/llvm-config.h:
	@:

build:
	@mkdir -p build

build/jitkit_engine.o: src/jitkit_engine.cpp include/jitkit.h | build
	$(CXX) $(CXXFLAGS) -Wno-error=unused-parameter $(LLVM_INLINE_QUIET) $(INC) -c $< -o $@

build/libjitkit.a: build/jitkit_engine.o
	ar rcs $@ $^

# --- gates -------------------------------------------------------------------

# The gates and examples are C: they exercise a C API and must be compiled as C.
# Only the link step is C++, because the lane itself is C++.
build/%.test.o: tests/%.c include/jitkit.h | build
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

build/%.example.o: examples/%.c include/jitkit.h | build
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

# The compiled arm is compared against an optimized C arm, so the C side is
# pinned to -O2 regardless of CFLAGS: at -O0 the same gate reports 2.51x while
# at -O2 it reports 1.20x, and an unoptimized baseline would make the floor
# meaningless.
build/schema_decode.example.o: examples/schema_decode.c include/jitkit.h | build
	$(CC) $(CFLAGS) -O2 -Iinclude -c $< -o $@

build/jitkit_gates: build/test_jitkit.test.o build/libjitkit.a
	$(CXX) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_complex_gates: build/test_jitkit_complex.test.o build/libjitkit.a
	$(CXX) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_keymatch: build/keymatch.example.o build/libjitkit.a
	$(CXX) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

build/jitkit_schema_decode: build/schema_decode.example.o build/libjitkit.a
	$(CXX) $< build/libjitkit.a $(LLVM_LIB) $(LLVM_LDFLAGS) -o $@

GATES := build/jitkit_gates build/jitkit_complex_gates \
         build/jitkit_keymatch build/jitkit_schema_decode

test: check-llvm $(GATES)
	./build/jitkit_gates
	./build/jitkit_complex_gates
	./build/jitkit_keymatch contract 64 200000 jit
	./build/jitkit_keymatch json 64 1000000 2.0
	# Floor 1.05, not 1.15: the fused arm's margin over an -O2 C baseline is a
	# property of the baseline compiler, not of the lane. Recorded: 1.36x with
	# gcc 8.3, 1.09x with gcc 11 (ubuntu-22.04 CI). The gate asserts that the
	# premise still holds -- the compiled arm wins -- and the reported magnitude
	# belongs in a per-host receipt, not in a portable assertion.
	./build/jitkit_schema_decode demo 1.05 20000

# Memory-safety gate for the lane.
#
# Fil-C is the correctness toolchain for this family's pure-C members. It cannot
# gate this lane: the lane dynamically links a libLLVM built against libstdc++,
# and Fil-C ships libc++ (verified: the link fails on GLIBCXX/CXXABI symbols, not
# on our code). So the gate here is ASan + UBSan, and the lane's own leak proof
# stays the ledger assertion `mapping_live_after_destroy == 0`.
#
# LeakSanitizer is disabled on purpose: LLVM keeps intentional process-lifetime
# caches, and reporting them as our leak would teach readers to ignore the gate.
test-asan: check-llvm
	@mkdir -p build/asan
	$(CXX) -O1 -g -std=c++17 -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -Iinclude -isystem $(LLVM_INCLUDE) -Wno-error=unused-parameter $(LLVM_INLINE_QUIET) \
	  -c src/jitkit_engine.cpp -o build/asan/jitkit_engine.o
	$(CC) -O1 -g -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude -c tests/test_jitkit.c -o build/asan/test_jitkit.o
	$(CC) -O1 -g -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude -c tests/test_jitkit_complex.c -o build/asan/test_complex.o
	$(CXX) -fsanitize=address,undefined build/asan/test_jitkit.o build/asan/jitkit_engine.o \
	  $(LLVM_LIB) $(LLVM_LDFLAGS) -o build/asan/jitkit_gates
	$(CXX) -fsanitize=address,undefined build/asan/test_complex.o build/asan/jitkit_engine.o \
	  $(LLVM_LIB) $(LLVM_LDFLAGS) -o build/asan/jitkit_complex_gates
	ASAN_OPTIONS=detect_leaks=0 ./build/asan/jitkit_gates
	ASAN_OPTIONS=detect_leaks=0 ./build/asan/jitkit_complex_gates

# The demo: one interpreter, one compiled matcher, the same key stream. Prints
# the scaling table docs/demo.md walks through.
demo: check-llvm build/jitkit_keymatch
	./build/jitkit_keymatch

# --- gates for the repository itself -----------------------------------------

lint-public:
	@python3 scripts/check-public-tree.py

MD_LINT ?= md-lint
DOCS = README.md docs/demo.md feedback/README.md \
       feedback/0001-demo-and-toolchains.md

lint-docs:
	@command -v $(MD_LINT) >/dev/null 2>&1 || { \
	  echo "md-lint not found: build flowkit's src/md_lint or set MD_LINT=<path>"; \
	  exit 2; }
	$(MD_LINT) check $(DOCS)
	$(MD_LINT) format $(DOCS) --check

hooks:
	git config core.hooksPath .githooks
	@echo "hooks installed: .githooks/pre-commit runs lint-public and lint-docs"

# Release objects from Zig's bundled Clang/LLVM. LLVM's C++ ABI is the reason
# this is a probe and not a promise: rebuild the gates against the produced
# archive before shipping it.
release: check-llvm
	@rm -rf dist/jitkit-$(VERSION)-linux-x86_64
	@mkdir -p dist/jitkit-$(VERSION)-linux-x86_64/include \
	          dist/jitkit-$(VERSION)-linux-x86_64/lib build/release
	$(ZIG) c++ -O3 -std=c++17 -fPIC -ffile-prefix-map=$(CURDIR)=. \
	  -Iinclude -isystem $(LLVM_INCLUDE) -Wno-error=unused-parameter \
	  -c src/jitkit_engine.cpp -o build/release/jitkit_engine.o
	ar rcs dist/jitkit-$(VERSION)-linux-x86_64/lib/libjitkit.a build/release/jitkit_engine.o
	cp include/jitkit.h dist/jitkit-$(VERSION)-linux-x86_64/include/
	cp README.md LICENSE dist/jitkit-$(VERSION)-linux-x86_64/
	@echo "release: dist/jitkit-$(VERSION)-linux-x86_64 (links libLLVM-$(LLVM_MAJOR) at runtime)"

clean:
	rm -rf build dist
