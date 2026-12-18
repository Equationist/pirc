#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end differential test suite for frontends/c3-pir (C3 -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream c3c (LLVM backend) reference execution (stdout + exit code oracle)
#   2. HIR verification (`pirc --verify-hir`)
#   3. LIR interpreter differential check (`pirc --interp -O0` vs `-O2`, where libc/stdlib-free)
#   4. Native host target execution (`-O0` and `-O2`) vs upstream c3c stdout
#   5. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available) vs upstream c3c stdout
#   6. Debug `loc` directive check (`-g --emit-pir`)
#   7. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)
#   8. Targeted PIR regression checks (AVR EXPR_TYPEID_INFO alignment, @packed alignment, unsupported builtin diagnostic)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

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
        08_interfaces_and_any|12_globals_init_fini|15_std_library|21_dynamic_dispatch)
            stdlib_flags=()
            up_stdlib_flags=()
            do_interp=0
            ;;
        02_floats_and_math|11_fnptrs_and_lambdas|14_c_abi_and_varargs|20_builtins_atomics_simd_math)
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
    if ! pir_fe_run "$TMP_DIR/${name}_ref_build.out" "$TMP_DIR/${name}_ref_build.err" \
            "$C3_UPSTREAM" compile ${up_stdlib_flags[@]+"${up_stdlib_flags[@]}"} -o "$ref_bin" "$src" ${extra_srcs[@]+"${extra_srcs[@]}"}; then
        echo "  FAIL [$name]: upstream c3c compile failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_ref_build.out" "$TMP_DIR/${name}_ref_build.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$ref_out" "$TMP_DIR/${name}_ref.err" "$ref_bin"; then
        echo "  FAIL [$name]: upstream c3c reference execution failed (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_ref.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_emit.err" \
            "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --target="$TARGET" --emit-pir "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$pir"; then
        echo "  FAIL [$name]: c3-pir --emit-pir failed (rc=$PIR_FE_RC):"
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
        if ! pir_fe_diff_output "[$name] --interp -O0" "$ref_out" "$TMP_DIR/${name}_interp0.out"; then
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_run "$TMP_DIR/${name}_interp2.out" "$TMP_DIR/${name}_interp2.err" "$PIRC" --interp -O2 "$pir"; then
            echo "  FAIL [$name]: pirc --interp -O2 failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_interp2.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "[$name] --interp -O2" "$ref_out" "$TMP_DIR/${name}_interp2.out"; then
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 4. Native host target (-O0 and -O2)
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o0.err" \
            "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --pirc="$PIRC" --target="$TARGET" -O0 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$TMP_DIR/${name}_o0.out" "$TMP_DIR/${name}_o0_run.err" "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o0_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "[$name] native $TARGET -O0" "$ref_out" "$TMP_DIR/${name}_o0.out"; then
        FAIL=$((FAIL + 1))
        return
    fi

    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o2.err" \
            "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --pirc="$PIRC" --target="$TARGET" -O2 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$TMP_DIR/${name}_o2.out" "$TMP_DIR/${name}_o2_run.err" "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o2_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "[$name] native $TARGET -O2" "$ref_out" "$TMP_DIR/${name}_o2.out"; then
        FAIL=$((FAIL + 1))
        return
    fi

    # 5. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_x64.err" \
                "$C3_PIR" ${stdlib_flags[@]+"${stdlib_flags[@]}"} --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" ${extra_srcs[@]+"${extra_srcs[@]}"} -o "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_run "$TMP_DIR/${name}_x64.out" "$TMP_DIR/${name}_x64_run.err" arch -x86_64 "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero (rc=$PIR_FE_RC)"
            cat "$TMP_DIR/${name}_x64_run.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "[$name] x86_64 -O2" "$ref_out" "$TMP_DIR/${name}_x64.out"; then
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
if pir_fe_run_quiet "$TMP_DIR/dbg.err" \
        "$C3_PIR" --no-stdlib -g --target="$TARGET" --emit-pir "$ROOT/tests/c3/03_control_flow.c3" -o "$DBG_PIR" \
    && pir_fe_check_debug_pir "$PIRC" "$DBG_PIR" "[debug loc directives]"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    cat "$TMP_DIR/dbg.err"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[c3-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
RV64_PIR="$TMP_DIR/03_rv64.pir"
if pir_fe_run_quiet "$TMP_DIR/rv64_emit.err" \
        "$C3_PIR" --no-stdlib --target=riscv64-unknown-linux-gnu --emit-pir "$ROOT/tests/c3/03_control_flow.c3" -o "$RV64_PIR" \
    && pir_fe_check_cross_asm "$PIRC" "riscv64-unknown-linux-gnu" "$RV64_PIR" "$TMP_DIR/03_rv64.s" "[cross-target riscv64-unknown-linux-gnu]"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    cat "$TMP_DIR/rv64_emit.err"
    FAIL=$((FAIL + 1))
fi

# 8a. Targeted PIR check: AVR EXPR_TYPEID_INFO must use ptr_align (align 1), never align 2
echo "[c3-pir] Targeted check (AVR EXPR_TYPEID_INFO alignment)..."
AVR_SRC="$TMP_DIR/avr_typeid_check.c3"
AVR_PIR="$TMP_DIR/avr_typeid_check.pir"
cat >"$AVR_SRC" <<'EOF'
module avr_ti;
fn sz inspect(typeid t)
{
	sz acc = t.size;
	acc += t.len;
	typeid inn = t.inner;
	typeid par = t.parent;
	String[] nms = t.names;
	acc += inn.size;
	acc += par.size;
	acc += (sz)nms.len;
	acc += (sz)t.kind;
	return acc;
}
fn short main() { return (short)inspect(int::typeid); }
EOF
if pir_fe_run_quiet "$TMP_DIR/avr_ti.err" \
        "$C3_PIR" --no-stdlib --target=avr-unknown-elf --emit-pir "$AVR_SRC" -o "$AVR_PIR" \
    && pir_fe_run_quiet "$TMP_DIR/avr_ti_verify.err" "$PIRC" --verify-hir "$AVR_PIR" \
    && awk '/^\.proc .*@avr_ti__inspect/,/^\.endproc/' "$AVR_PIR" | grep -q 'load\.ptr .*, align 1$' \
    && awk '/^\.proc .*@avr_ti__inspect/,/^\.endproc/' "$AVR_PIR" | grep -q 'load\.i16 .*, align 1$' \
    && ! awk '/^\.proc .*@avr_ti__inspect/,/^\.endproc/' "$AVR_PIR" | awk '/ptr_add/{getline; print}' | grep -qE 'align [248]$'; then
    echo "  PASS [avr EXPR_TYPEID_INFO align 1]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [avr EXPR_TYPEID_INFO align 1]"
    cat "$TMP_DIR/avr_ti.err" "$TMP_DIR/avr_ti_verify.err" 2>/dev/null || true
    awk '/^\.proc .*@avr_ti__inspect/,/^\.endproc/' "$AVR_PIR" 2>/dev/null | grep -E '(ptr_add|load\.|store\.)' || true
    FAIL=$((FAIL + 1))
fi

# 8b. Targeted PIR check: @packed struct fields must emit align 1 loads and stores
echo "[c3-pir] Targeted check (@packed struct align 1)..."
PACKED_PIR="$TMP_DIR/19_cf_slices_vecs_packed.pir"
if [ -s "$PACKED_PIR" ] \
    && grep -qE 'load\.i32 .*align 1$' "$PACKED_PIR" \
    && grep -qE 'store\.i32 .*align 1$' "$PACKED_PIR" \
    && grep -qE 'load\.i64 .*align 1$' "$PACKED_PIR" \
    && grep -qE 'store\.i64 .*align 1$' "$PACKED_PIR"; then
    echo "  PASS [@packed struct align 1 loads/stores]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [@packed struct align 1 loads/stores]"
    FAIL=$((FAIL + 1))
fi

# 8c. Targeted diagnostic check: unsupported builtin must report an error instead of returning 0
echo "[c3-pir] Targeted check (unsupported builtin diagnostic)..."
UNSUP_SRC="$TMP_DIR/unsupported_builtin_check.c3"
UNSUP_PIR="$TMP_DIR/unsupported_builtin_check.pir"
cat >"$UNSUP_SRC" <<'EOF'
module unsup;
fn int main()
{
	return $$get_rounding_mode();
}
EOF
if ! pir_fe_run_quiet "$TMP_DIR/unsup.err" \
        "$C3_PIR" --no-stdlib --target="$TARGET" --emit-pir "$UNSUP_SRC" -o "$UNSUP_PIR" \
    && grep -qi 'unsupported.*builtin' "$TMP_DIR/unsup.err"; then
    echo "  PASS [unsupported builtin diagnostic]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [unsupported builtin diagnostic] (rc=$PIR_FE_RC)"
    cat "$TMP_DIR/unsup.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

pir_fe_summary "c3-pir" "$PASS" "$FAIL"
