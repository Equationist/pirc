#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end differential test suite for frontends/c2-pir (C2 -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream c2c (C backend) reference execution (stdout + exit code oracle, isolated in TMP_DIR)
#   2. HIR verification (`pirc --verify-hir`)
#   3. LIR interpreter differential check (`pirc --interp -O0` vs `-O2`, where libc-free)
#   4. Native host target execution (`-O0` and `-O2`) vs upstream c2c stdout
#   5. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available) vs upstream c2c stdout
#   6. Debug `.loc`/`.dbg_*` directive check (`-g --emit-pir`, enc=address, distinct t_agg_<bits>)
#   7. Structural PIR invariants (single global .tls, string dedup, extern noreturn, volatile)
#   8. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`, `x86_64-pc-windows-msvc`)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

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
    local ref_err="$TMP_DIR/${name}_ref.err"
    local bin_o0="$TMP_DIR/${name}_host_o0"
    local bin_o2="$TMP_DIR/${name}_host_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"

    # 1. Upstream c2c reference oracle (isolated in ref_dir with tests symlink so ROOT/output is never touched)
    rm -rf "$ref_dir"
    mkdir -p "$ref_dir"
    ln -sfn "$ROOT/tests" "$ref_dir/tests"
    local ref_bin="$ref_dir/output/${name}/${name}"
    if ! (cd "$ref_dir" && C2_LIBDIR="$C2_LIBDIR_VAL" C2_PLUGINDIR="$C2_UPSTREAM_DIR/output/plugins" \
          "$C2_UPSTREAM" --noplugins --quiet ${up_flags[@]+"${up_flags[@]}"} -o "$name" "$src" ${extra_srcs[@]+"${extra_srcs[@]}"}) >"$TMP_DIR/${name}_ref_build.log" 2>&1; then
        echo "  FAIL [$name]: upstream c2c compile failed:"
        cat "$TMP_DIR/${name}_ref_build.log"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ ! -x "$ref_bin" ]; then
        echo "  FAIL [$name]: upstream c2c did not produce $ref_bin"
        cat "$TMP_DIR/${name}_ref_build.log"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$ref_out" "$ref_err" "$ref_bin"; then
        echo "  FAIL [$name]: upstream c2c reference execution failed (rc=$PIR_FE_RC)"
        cat "$ref_err"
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
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_verify.err" "$PIRC" --verify-hir "$pir"; then
        echo "  FAIL [$name]: pirc --verify-hir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 3. LIR interpreter (-O0 and -O2)
    if [ "$do_interp" -eq 1 ]; then
        if ! pir_fe_run "$TMP_DIR/${name}_interp0.out" "$TMP_DIR/${name}_interp0.err" "$PIRC" --interp -O0 "$pir"; then
            echo "  FAIL [$name]: pirc --interp -O0 failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_interp0.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "$name --interp -O0" "$ref_out" "$TMP_DIR/${name}_interp0.out"; then
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_run "$TMP_DIR/${name}_interp2.out" "$TMP_DIR/${name}_interp2.err" "$PIRC" --interp -O2 "$pir"; then
            echo "  FAIL [$name]: pirc --interp -O2 failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_interp2.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "$name --interp -O2" "$ref_out" "$TMP_DIR/${name}_interp2.out"; then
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
    if ! pir_fe_run "$TMP_DIR/${name}_o0.out" "$TMP_DIR/${name}_o0_run.err" "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned rc=$PIR_FE_RC"
        cat "$TMP_DIR/${name}_o0_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "$name native -O0" "$ref_out" "$TMP_DIR/${name}_o0.out"; then
        FAIL=$((FAIL + 1))
        return
    fi

    if ! (cd "$ROOT" && "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target="$TARGET" ${extra_flags[@]+"${extra_flags[@]}"} -O2 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_o2") 2>"$TMP_DIR/${name}_o2.err"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed:"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$TMP_DIR/${name}_o2.out" "$TMP_DIR/${name}_o2_run.err" "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned rc=$PIR_FE_RC"
        cat "$TMP_DIR/${name}_o2_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "$name native -O2" "$ref_out" "$TMP_DIR/${name}_o2.out"; then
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
        if ! pir_fe_run "$TMP_DIR/${name}_x64.out" "$TMP_DIR/${name}_x64_run.err" arch -x86_64 "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned rc=$PIR_FE_RC"
            cat "$TMP_DIR/${name}_x64_run.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "$name x86_64 -O2" "$ref_out" "$TMP_DIR/${name}_x64.out"; then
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

# 6. Debug loc + structured debug metadata check (including enc=address & distinct t_agg_<bits>)
echo "[c2-pir] Debug loc & metadata check..."
DBG_PIR="$TMP_DIR/17_debug.pir"
if "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" -g --target="$TARGET" --emit-pir "$ROOT/tests/c2/17_regression_tls_and_attrs.c2" -o "$DBG_PIR" 2>"$TMP_DIR/dbg.err" \
    && pir_fe_check_debug_pir "$PIRC" "$DBG_PIR" "debug metadata" \
    && grep -q '^\.dbg_proc ' "$DBG_PIR" \
    && grep -q '^    \.dbg_declare ' "$DBG_PIR" \
    && grep -q '^\.dbg_base !t_ptr, .*enc=address' "$DBG_PIR" \
    && grep -q '^\.dbg_base !t_agg_64, ' "$DBG_PIR" \
    && grep -q '^\.dbg_base !t_agg_192, ' "$DBG_PIR"; then
    echo "  PASS [debug loc & dbg metadata]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc & dbg metadata]"
    cat "$TMP_DIR/dbg.err" || true
    FAIL=$((FAIL + 1))
fi

# 7. Structural PIR invariants check (global .tls dedup, string dedup, extern noreturn, volatile)
echo "[c2-pir] Structural PIR invariants check..."
TLS_PIR="$TMP_DIR/17_regression_tls_and_attrs.pir"
CORE_PIR="$TMP_DIR/16_regression_core.pir"
tls_count="$(grep -c '^\.tls ' "$TLS_PIR" || true)"
sl_tls_count="$(grep -c '^\.tls @__c2_sl_' "$TLS_PIR" || true)"
dedup_str_count="$(grep -c 'DEDUP_TAG_STRING' "$TLS_PIR" || true)"
if [ "$tls_count" -eq 1 ] \
    && [ "$sl_tls_count" -eq 0 ] \
    && [ "$dedup_str_count" -eq 1 ] \
    && grep -q '^\.proc extern @exit .*, noreturn' "$TLS_PIR" \
    && grep -q '\[volatile\]' "$CORE_PIR"; then
    echo "  PASS [PIR invariants: single .tls, string dedup, extern noreturn, volatile]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [PIR invariants]: tls=$tls_count sl_tls=$sl_tls_count dedup_str=$dedup_str_count"
    FAIL=$((FAIL + 1))
fi

# 8. Cross-target PIR -> assembly checks (RISC-V 64 & Windows x86_64 LLP64)
echo "[c2-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
RV64_PIR="$TMP_DIR/03_rv64.pir"
if "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu --emit-pir "$ROOT/tests/c2/03_control_flow.c2" -o "$RV64_PIR" 2>"$TMP_DIR/rv64.err" \
    && pir_fe_check_cross_asm "$PIRC" riscv64-unknown-linux-gnu "$RV64_PIR" "$TMP_DIR/03_rv64.s" "riscv64"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    cat "$TMP_DIR/rv64.err" || true
    FAIL=$((FAIL + 1))
fi

echo "[c2-pir] Cross-target check (x86_64-pc-windows-msvc LLP64)..."
WIN64_PIR="$TMP_DIR/12_win64.pir"
if "$C2_PIR" --libdir="$C2_LIBDIR_VAL" --pirc="$PIRC" --target=x86_64-pc-windows-msvc --emit-pir "$ROOT/tests/c2/12_builtins_and_intrinsics.c2" -o "$WIN64_PIR" 2>"$TMP_DIR/win64.err" \
    && pir_fe_check_cross_asm "$PIRC" x86_64-pc-windows-msvc "$WIN64_PIR" "$TMP_DIR/12_win64.s" "win64" \
    && grep -q 'clz\.i32' "$WIN64_PIR"; then
    echo "  PASS [cross-target x86_64-pc-windows-msvc LLP64]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target x86_64-pc-windows-msvc LLP64]"
    cat "$TMP_DIR/win64.err" || true
    FAIL=$((FAIL + 1))
fi

pir_fe_summary "c2-pir" "$PASS" "$FAIL"
