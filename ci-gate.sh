#!/bin/bash
# Build and gate the jitkit lane when the host actually has LLVM.
#
# The lane is opt-in, so a plain repository build never needs LLVM. This script
# finds an installation, builds the lane, runs its five gates, and reports why it
# did nothing when LLVM is absent -- a silent pass would be a fake gate.
#
# Usage: ci-gate.sh [build-dir]
#
# Environment:
#   JITKIT_LLVM_ROOT   explicit installation root
#   JITKIT_REQUIRE_LLVM=1  treat a missing installation as a failure (CI sets
#                          this, so a skip can never look like a pass)
#   MAKE_BIN           make binary to use
#
# Writes <build-dir>/jitkit-receipt.json so the outcome is readable as evidence,
# not only as console text.
set -u

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${1:-.tmp/jitkit}
root_override=${JITKIT_LLVM_ROOT:-}
require_llvm=${JITKIT_REQUIRE_LLVM:-0}
receipt="$build_dir/jitkit-receipt.json"
mkdir -p "$build_dir" || exit 1

emit_receipt() { # mode detail [llvm_root llvm_version]
    {
        printf '{\n'
        printf '  "schema": 1,\n'
        printf '  "lane": "jitkit",\n'
        printf '  "mode": "%s",\n' "$1"
        printf '  "detail": "%s",\n' "$2"
        if [ "$require_llvm" = "1" ]; then
            printf '  "require_llvm": true,\n'
        else
            printf '  "require_llvm": false,\n'
        fi
        if [ -n "${3:-}" ]; then
            printf '  "llvm_root": "%s",\n' "$3"
            printf '  "llvm_version": "%s",\n' "${4:-}"
        fi
        printf '  "finished_at_utc": "%s"\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
        printf '}\n'
    } > "$receipt"
    echo "jitkit: receipt $receipt"
}

probe() { # candidate root -> 0 when it looks like an LLVM installation
    [ -n "$1" ] || return 1
    [ -f "$1/include/llvm/ExecutionEngine/Orc/LLJIT.h" ] || return 1
    ls "$1"/lib/libLLVM*.so >/dev/null 2>&1 || return 1
    return 0
}

llvm_root=""
if [ -n "$root_override" ]; then
    # An explicit root is an instruction, not a hint. Falling back to some other
    # installation would report a gate result for a toolchain nobody asked for.
    if ! probe "$root_override"; then
        echo "jitkit: JITKIT_LLVM_ROOT=$root_override is not an LLVM installation (headers + libLLVM)"
        emit_receipt "failed" "explicit JITKIT_LLVM_ROOT is not an LLVM installation" "$root_override"
        exit 1
    fi
    llvm_root=$root_override
else
    candidates="/opt/llvm20 /opt/llvm18 /opt/llvm17 /opt/llvm16 /opt/llvm15 /opt/llvm14 /opt/llvm"
    for version in 20 19 18 17 16 15 14 13; do
        candidates="$candidates /usr/lib/llvm-$version"
    done
    candidates="$candidates /usr"
    for candidate in $candidates; do
        if probe "$candidate"; then
            llvm_root=$candidate
            break
        fi
    done
fi

if [ -z "$llvm_root" ]; then
    echo "jitkit: no LLVM installation with C++ headers and libLLVM found"
    echo "jitkit: probed: /opt/llvm{14..20} /usr/lib/llvm-{13..20} /usr"
    emit_receipt "skipped" "no llvm installation found" ""
    if [ "$require_llvm" = "1" ]; then
        echo "jitkit: JITKIT_REQUIRE_LLVM=1, so this is a failure, not a skip"
        exit 1
    fi
    echo "jitkit: lane unbuilt; set JITKIT_LLVM_ROOT to build it"
    exit 0
fi

make_bin=${MAKE_BIN:-make}
if ! command -v "$make_bin" >/dev/null 2>&1; then
    echo "jitkit: no make on PATH (set MAKE_BIN to pin one)"
    emit_receipt "skipped" "no make on path" ""
    if [ "$require_llvm" = "1" ]; then
        echo "jitkit: JITKIT_REQUIRE_LLVM=1, so this is a failure, not a skip"
        exit 1
    fi
    exit 0
fi

echo "jitkit: using LLVM at $llvm_root"
# One build graph: the Makefile in the project root. The receipt directory is the
# only per-run state, so a gate run never writes into the checkout.
"$make_bin" -C "$source_dir" LLVM_ROOT="$llvm_root" -B \
    build/jitkit_gates build/jitkit_complex_gates build/jitkit_opt_gates \
    build/jitkit_ir_gates || exit 1

lib_dir="$llvm_root/lib"
if [ -d "$llvm_root/lib64" ]; then
    lib_dir="$llvm_root/lib64:$lib_dir"
fi
gates_output=$(LD_LIBRARY_PATH="$lib_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$source_dir/build/jitkit_gates" 2>&1)
gates_status=$?
for extra_gate in jitkit_complex_gates jitkit_opt_gates jitkit_ir_gates; do
    extra_output=$(LD_LIBRARY_PATH="$lib_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        "$source_dir/build/$extra_gate" 2>&1)
    extra_status=$?
    printf '%s\n' "$extra_output"
    if [ $extra_status -ne 0 ]; then
        gates_status=$extra_status
        gates_output="$extra_output"
        break
    fi
done
printf '%s\n' "$gates_output"
if [ $gates_status -ne 0 ]; then
    emit_receipt "failed" "gates failed" ""
    exit $gates_status
fi
llvm_version=$(printf '%s\n' "$gates_output" | sed -n 's/^jitkit llvm //p' | head -1)
if [ -z "$llvm_version" ]; then
    llvm_version=$(printf '%s\n' "$gates_output" | \
        sed -n 's/^jitkit optimization gates (llvm \(.*\))$/\1/p' | head -1)
fi
if [ -z "$llvm_version" ]; then
    llvm_version=$(printf '%s\n' "$gates_output" | \
        sed -n 's/^jitkit IR-level gates (llvm \(.*\))$/\1/p' | head -1)
fi
emit_receipt "gated" "gates passed" "$llvm_root" "$llvm_version"
