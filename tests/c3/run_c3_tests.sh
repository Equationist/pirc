#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end differential test suite for frontends/c3-pir (C3 -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream c3c (LLVM backend) reference execution (stdout + exit code oracle)
#   2. HIR verification (`pirc --verify-hir`)
#   3. LIR interpreter differential check (`c3-pir --interp -O0` vs `-O2`, where libc/stdlib-free)
#   4. Native ARM64 macOS execution (`-O0` and `-O2`) vs upstream c3c stdout
#   5. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available) vs upstream c3c stdout
#   6. Debug `loc` directive check (`-g --emit-pir`)
#   7. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
C3_PIR="${C3_PIR:-$ROOT/frontends/c3-pir/bin/c3-pir}"
C3_UPSTREAM="${C3_UPSTREAM:-$ROOT/frontends/c3-pir/build/upstream/c3-release/c3c}"
TMP_DIR="$ROOT/frontends/c3-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$C3_PIR" ]; then
    echo "FAIL: c3-pir not found at $C3_PIR" >&2
    exit 1
fi
if [ ! -x "$C3_UPSTREAM" ]; then
    echo "FAIL: upstream c3c not found at $C3_UPSTREAM (run 'make -C frontends/c3-pir release-c3c')" >&2
    exit 1
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .c3)"
    local extra_srcs=()
    local stdlib_flags=("--no-stdlib")
    local up_stdlib_flags=("--use-stdlib=no")
    local do_interp=1

    case "$name" in
        08_interfaces_and_any|12_globals_init_fini|15_std_library)
            stdlib_flags=()
            up_stdlib_flags=()
            do_interp=0
            ;;
        02_floats_and_math|11_fnptrs_and_lambdas|14_c_abi_and_varargs)
            # Uses libm / qsort C callback / snprintf
            do_interp=0
            ;;
        16_multi_file)
            extra_srcs=("$ROOT/tests/c3/helper_mod.c3")
            ;;
    esac

    local pir="$TMP_DIR/${name}.pir"
    local ref_bin="$TMP_DIR/${name}_ref"
    local ref_out="$TMP_DIR/${name}_ref.out"
    local bin_o0="$TMP_DIR/${name}_arm64_o0"
    local bin_o2="$TMP_DIR/${name}_arm64_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"

    # 1. Upstream c3c reference oracle
    if ! "$C3_UPSTREAM" compile ${up_stdlib_flags[@]+"${up_stdlib_flags[@]}"} -o "$ref_bin" "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} >"$TMP_DIR/${name}_ref_build.log" 2>&1; then
        echo "  FAIL [$name]: upstream c3c compile failed:"
        cat "$TMP_DIR/${name}_ref_build.log"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$ref_bin" >"$ref_out"; then
        echo "  FAIL [$name]: upstream c3c reference execution failed"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --target="$TARGET" --emit-pir "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$pir" 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: c3-pir --emit-pir failed:"
        cat "$TMP_DIR/${name}_emit.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC" --verify-hir "$pir" 2>"$TMP_DIR/${name}_verify.err"; then
        echo "  FAIL [$name]: pirc --verify-hir failed:"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 3. LIR interpreter (-O0 and -O2)
    if [ "$do_interp" -eq 1 ]; then
        if ! "$PIRC" --interp -O0 "$pir" >"$TMP_DIR/${name}_interp0.out" 2>"$TMP_DIR/${name}_interp0.err"; then
            echo "  FAIL [$name]: pirc --interp -O0 failed:"
            cat "$TMP_DIR/${name}_interp0.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cmp -s "$ref_out" "$TMP_DIR/${name}_interp0.out"; then
            echo "  FAIL [$name]: --interp -O0 output mismatch vs upstream c3c:"
            diff -u "$ref_out" "$TMP_DIR/${name}_interp0.out" || true
            FAIL=$((FAIL + 1))
            return
        fi
        if ! "$PIRC" --interp -O2 "$pir" >"$TMP_DIR/${name}_interp2.out" 2>"$TMP_DIR/${name}_interp2.err"; then
            echo "  FAIL [$name]: pirc --interp -O2 failed:"
            cat "$TMP_DIR/${name}_interp2.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cmp -s "$ref_out" "$TMP_DIR/${name}_interp2.out"; then
            echo "  FAIL [$name]: --interp -O2 output mismatch vs upstream c3c:"
            diff -u "$ref_out" "$TMP_DIR/${name}_interp2.out" || true
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 4. Native host target (-O0 and -O2)
    if ! "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --pirc="$PIRC" --target="$TARGET" -O0 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_o0" 2>"$TMP_DIR/${name}_o0.err"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed:"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o0" >"$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! cmp -s "$ref_out" "$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native $TARGET -O0 output mismatch vs upstream c3c:"
        diff -u "$ref_out" "$TMP_DIR/${name}_o0.out" || true
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --pirc="$PIRC" --target="$TARGET" -O2 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_o2" 2>"$TMP_DIR/${name}_o2.err"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed:"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o2" >"$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! cmp -s "$ref_out" "$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native $TARGET -O2 output mismatch vs upstream c3c:"
        diff -u "$ref_out" "$TMP_DIR/${name}_o2.out" || true
        FAIL=$((FAIL + 1))
        return
    fi

    # 5. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_x64" 2>"$TMP_DIR/${name}_x64.err"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed:"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! arch -x86_64 "$bin_x64" >"$TMP_DIR/${name}_x64.out"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero ($?)"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cmp -s "$ref_out" "$TMP_DIR/${name}_x64.out"; then
            echo "  FAIL [$name]: x86_64 -O2 output mismatch vs upstream c3c:"
            diff -u "$ref_out" "$TMP_DIR/${name}_x64.out" || true
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[c3-pir] Running C3 -> PIR differential test suite..."
for f in "$ROOT"/tests/c3/[0-9][0-9]_*.c3; do
    run_one "$f"
done

# 6. Debug loc directives check
echo "[c3-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/03_debug.pir"
if "$C3_PIR" --no-stdlib -g --target="$TARGET" --emit-pir "$ROOT/tests/c3/03_control_flow.c3" -o "$DBG_PIR" 2>"$TMP_DIR/dbg.err" \
    && grep -q "^    \.loc 0," "$DBG_PIR" \
    && "$PIRC" --verify-hir "$DBG_PIR" 2>>"$TMP_DIR/dbg.err"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    cat "$TMP_DIR/dbg.err"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[c3-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
if "$C3_PIR" --no-stdlib --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/c3/03_control_flow.c3" -o "$TMP_DIR/03_rv64.s" 2>"$TMP_DIR/rv64.err"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    cat "$TMP_DIR/rv64.err"
    FAIL=$((FAIL + 1))
fi

echo "[c3-pir] Summary: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
