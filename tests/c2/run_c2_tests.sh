#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end differential test suite for frontends/c2-pir (C2 -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream c2c (C backend) reference execution (stdout + exit code oracle)
#   2. HIR verification (`pirc --verify-hir`)
#   3. LIR interpreter differential check (`pirc --interp -O0` vs `-O2`, where libc-free)
#   4. Native host target execution (`-O0` and `-O2`) vs upstream c2c stdout
#   5. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available) vs upstream c2c stdout
#   6. Debug `.loc`/`.dbg_*` directive check (`-g --emit-pir`)
#   7. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
C2_PIR="${C2_PIR:-$ROOT/frontends/c2-pir/bin/c2-pir}"
C2_UPSTREAM_DIR="${C2_UPSTREAM_DIR:-$ROOT/frontends/c2-pir/build/upstream/c2compiler}"
C2_UPSTREAM="${C2_UPSTREAM:-$C2_UPSTREAM_DIR/output/c2c/c2c}"
C2_LIBDIR_VAL="${C2_LIBDIR:-$C2_UPSTREAM_DIR/libs}"
TMP_DIR="$ROOT/frontends/c2-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$C2_PIR" ]; then
    echo "FAIL: c2-pir not found at $C2_PIR" >&2
    exit 1
fi
if [ ! -x "$C2_UPSTREAM" ]; then
    echo "FAIL: upstream c2c not found at $C2_UPSTREAM (run 'make -C frontends/c2-pir upstream-c2c')" >&2
    exit 1
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .c2)"
    local extra_srcs=()
    local extra_flags=()
    local up_flags=()
    local do_interp=1

    case "$name" in
        02_floats_and_math)
            extra_flags=("-lm")
            up_flags=("-lm")
            do_interp=0
            ;;
        10_fnptrs_and_callbacks|11_globals_static_tlocal|13_c_abi_and_varargs|15_embed_and_libc)
            # Uses qsort C callback / @(constructor)/@(destructor) / vsnprintf+errno / malloc+libc
            do_interp=0
            ;;
        14_multi_file)
            extra_srcs=("$ROOT/tests/c2/helper_mod.c2")
            ;;
    esac

    local pir="$TMP_DIR/${name}.pir"
    local ref_dir="$TMP_DIR/ref_${name}"
    local ref_out="$TMP_DIR/${name}_ref.out"
    local bin_o0="$TMP_DIR/${name}_host_o0"
    local bin_o2="$TMP_DIR/${name}_host_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"

    # 1. Upstream c2c reference oracle (run in ROOT so relative @(embed) paths match)
    rm -rf "$ref_dir"
    mkdir -p "$ref_dir"
    local ref_bin="$ref_dir/output/${name}/${name}"
    if ! (cd "$ROOT" && C2_LIBDIR="$C2_LIBDIR_VAL" C2_PLUGINDIR="$C2_UPSTREAM_DIR/output/plugins" \
          "$C2_UPSTREAM" --noplugins --quiet ${up_flags[@]+"${up_flags[@]}"} -o "$name" "$src" ${extra_srcs[@]+"${extra_srcs[@]}"}) >"$TMP_DIR/${name}_ref_build.log" 2>&1; then
        echo "  FAIL [$name]: upstream c2c compile failed:"
        cat "$TMP_DIR/${name}_ref_build.log"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ -x "$ROOT/output/${name}/${name}" ]; then
        mv "$ROOT/output/${name}/${name}" "$ref_dir/${name}"
        rm -rf "$ROOT/output/${name}"
        rmdir "$ROOT/output" 2>/dev/null || true
        ref_bin="$ref_dir/${name}"
    else
        echo "  FAIL [$name]: upstream c2c did not produce output/${name}/${name}"
        cat "$TMP_DIR/${name}_ref_build.log"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$ref_bin" >"$ref_out"; then
        echo "  FAIL [$name]: upstream c2c reference execution failed"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! (cd "$ROOT" && "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target="$TARGET" ${extra_flags[@]+"${extra_flags[@]}"} --emit-pir "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$pir") 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: c2-pir --emit-pir failed:"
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
            echo "  FAIL [$name]: --interp -O0 output mismatch vs upstream c2c:"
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
            echo "  FAIL [$name]: --interp -O2 output mismatch vs upstream c2c:"
            diff -u "$ref_out" "$TMP_DIR/${name}_interp2.out" || true
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 4. Native host target (-O0 and -O2)
    if ! (cd "$ROOT" && "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target="$TARGET" ${extra_flags[@]+"${extra_flags[@]}"} -O0 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_o0") 2>"$TMP_DIR/${name}_o0.err"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed:"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o0" >"$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! cmp -s "$ref_out" "$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native $TARGET -O0 output mismatch vs upstream c2c:"
        diff -u "$ref_out" "$TMP_DIR/${name}_o0.out" || true
        FAIL=$((FAIL + 1))
        return
    fi

    if ! (cd "$ROOT" && "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target="$TARGET" ${extra_flags[@]+"${extra_flags[@]}"} -O2 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_o2") 2>"$TMP_DIR/${name}_o2.err"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed:"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o2" >"$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! cmp -s "$ref_out" "$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native $TARGET -O2 output mismatch vs upstream c2c:"
        diff -u "$ref_out" "$TMP_DIR/${name}_o2.out" || true
        FAIL=$((FAIL + 1))
        return
    fi

    # 5. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! (cd "$ROOT" && "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target=x86_64-apple-darwin ${extra_flags[@]+"${extra_flags[@]}"} -O2 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_x64") 2>"$TMP_DIR/${name}_x64.err"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed:"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! arch -x86_64 "$bin_x64" >"$TMP_DIR/${name}_x64.out"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cmp -s "$ref_out" "$TMP_DIR/${name}_x64.out"; then
            echo "  FAIL [$name]: x86_64 -O2 output mismatch vs upstream c2c:"
            diff -u "$ref_out" "$TMP_DIR/${name}_x64.out" || true
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[c2-pir] Running C2 -> PIR differential test suite..."
for f in "$ROOT"/tests/c2/[0-9][0-9]_*.c2; do
    run_one "$f"
done

# 6. Debug loc + structured debug metadata check
echo "[c2-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/03_debug.pir"
if "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" -g --target="$TARGET" --emit-pir "$ROOT/tests/c2/03_control_flow.c2" -o "$DBG_PIR" 2>"$TMP_DIR/dbg.err" \
    && grep -q "^    \.loc 0," "$DBG_PIR" \
    && grep -q "^\.dbg_proc " "$DBG_PIR" \
    && grep -q "^    \.dbg_declare " "$DBG_PIR" \
    && "$PIRC" --verify-hir "$DBG_PIR" 2>>"$TMP_DIR/dbg.err"; then
    echo "  PASS [debug loc & dbg metadata]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc & dbg metadata]"
    cat "$TMP_DIR/dbg.err"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[c2-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
if "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/c2/03_control_flow.c2" -o "$TMP_DIR/03_rv64.s" 2>"$TMP_DIR/rv64.err"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    cat "$TMP_DIR/rv64.err"
    FAIL=$((FAIL + 1))
fi

echo "[c2-pir] Summary: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
