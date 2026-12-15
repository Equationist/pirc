#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# WebAssembly 32-bit (wasm32-unknown-unknown) backend verification gate:
#   1. Differential LIR interpreter oracle (wasm32-unknown-unknown -O0 & -O2)
#   2. WAT text emission (-S) & direct binary .wasm emission (-c --direct-obj)
#   3. Spec validation (WebAssembly.validate) & live V8 execution via Node.js
#   4. Byte-identical determinism check on both .wat and .wasm outputs

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_wasm32.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

NODE_BIN="${PIRC_NODE:-}"
if [ -z "$NODE_BIN" ]; then
    for cand in node /usr/local/bin/node /opt/homebrew/bin/node; do
        if command -v "$cand" >/dev/null 2>&1; then
            NODE_BIN="$cand"
            break
        fi
    done
fi

echo "[WASM32 gate] Runtime: NODE=${NODE_BIN:-none}"

# Tests requiring native setjmp/longjmp exception unwinding or 64-bit C ABI shims
# are validated with WebAssembly.validate() but skipped for live V8 execution.
is_validate_only() {
    case "$1" in
        16_pal_os_abi|22_mem_and_str_shims|audit_c1_obj_layout_and_relocs|audit_c2_arm64_macho_jt)
            return 0 ;;
        *)
            return 1 ;;
    esac
}

run_wasm_suite() {
    dir="$1"
    echo "[WASM32 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        # Skip target-specific files containing inline/naked assembly
        if grep -qE '(^[[:space:]]*\.asm([[:space:]]|$)|^\.proc.*,[[:space:]]*naked([^A-Za-z0-9_]|$))' "$f"; then
            continue
        fi

        # Reference interpreter run on wasm32 target (-O0)
        set +e
        "$BIN" --interp --target=wasm32-unknown-unknown -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=wasm32-unknown-unknown -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: WASM32 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            wat="$TMP_DIR/${base}_${opt#-}.wat"
            wasm="$TMP_DIR/${base}_${opt#-}.wasm"

            if ! "$BIN" --target=wasm32-unknown-unknown "$opt" -S "$f" -o "$wat" 2>"$TMP_DIR/wat.err"; then
                echo "FAIL: WASM32 WAT emission ($opt) failed on $f:"
                cat "$TMP_DIR/wat.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! grep -q '^(module$' "$wat"; then
                echo "FAIL: WASM32 WAT missing '(module' header on $f"
                FAIL=$((FAIL + 1))
                continue
            fi

            if ! "$BIN" --target=wasm32-unknown-unknown "$opt" --direct-obj -c "$f" -o "$wasm" 2>"$TMP_DIR/bin.err"; then
                echo "FAIL: WASM32 binary emission ($opt) failed on $f:"
                cat "$TMP_DIR/bin.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$NODE_BIN" ]; then
                if ! "$NODE_BIN" tests/wasm_run.mjs --validate-only "$wasm" 2>"$TMP_DIR/val.err"; then
                    echo "FAIL: WebAssembly.validate() rejected $f ($opt):"
                    cat "$TMP_DIR/val.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi

                if ! is_validate_only "$base" && ! grep -q '"__pir_setjmp"' "$wat" && [ "$ref_rc" -ne 1 ] && [ "$ref_rc" -ne 134 ]; then
                    set +e
                    "$NODE_BIN" tests/wasm_run.mjs "$wasm" >"$TMP_DIR/run.out" 2>"$TMP_DIR/run.err"
                    run_rc=$?
                    set -e
                    if [ "$run_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/run.out"; then
                        echo "FAIL: WASM32 live V8 mismatch on $f ($opt): ref_rc=$ref_rc wasm_rc=$run_rc"
                        echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                        echo "  run_out: $(cat "$TMP_DIR/run.out")"
                        echo "  run_err: $(cat "$TMP_DIR/run.err")"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
            fi

            PASS=$((PASS + 1))
        done
    done
}

run_wasm_suite tests/interp_exec
run_wasm_suite tests/hir_exec
run_wasm_suite tests/hir_m4_exec
run_wasm_suite tests/backend_stress

# Default arithmetic trap checks: flagless div_s/rem_s must trap on INT_MIN / -1
# for all integer widths (i8, i16, i32, i64), matching PIR's default [trap] semantics.
echo "[WASM32 gate] Checking default arithmetic traps (div_s/rem_s INT_MIN / -1)..."
check_wasm_trap() {
    name="$1"
    pir_body="$2"
    src="$TMP_DIR/trap_${name}.pir"
    wasm="$TMP_DIR/trap_${name}.wasm"
    printf '%s\n' "$pir_body" > "$src"
    if ! "$BIN" --target=wasm32-unknown-unknown -O0 --direct-obj -c "$src" -o "$wasm" 2>"$TMP_DIR/trap.err"; then
        echo "FAIL: WASM32 trap test [$name] compile failed:"
        cat "$TMP_DIR/trap.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" tests/wasm_run.mjs --validate-only "$wasm" 2>"$TMP_DIR/trap.err"; then
            echo "FAIL: WASM32 trap test [$name] invalid wasm"
            FAIL=$((FAIL + 1))
            return
        fi
        set +e
        "$NODE_BIN" tests/wasm_run.mjs "$wasm" >"$TMP_DIR/trap.out" 2>"$TMP_DIR/trap.err"
        trc=$?
        set -e
        if [ "$trc" -eq 0 ]; then
            echo "FAIL: WASM32 trap test [$name] returned 0 instead of trapping!"
            FAIL=$((FAIL + 1))
            return
        fi
    fi
    PASS=$((PASS + 1))
}

check_wasm_trap "div_s_i8" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i8 -128
    %b = const.i8 -1
    %q = div_s.i8 %a, %b
    %r = sext.i32 %q
    ret %r
.endproc'
check_wasm_trap "div_s_i16" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i16 -32768
    %b = const.i16 -1
    %q = div_s.i16 %a, %b
    %r = sext.i32 %q
    ret %r
.endproc'
check_wasm_trap "rem_s_i32" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i32 -2147483648
    %b = const.i32 -1
    %r = rem_s.i32 %a, %b
    ret %r
.endproc'
check_wasm_trap "rem_s_i64" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i64 -9223372036854775808
    %b = const.i64 -1
    %r = rem_s.i64 %a, %b
    %r32 = trunc.i32 %r
    ret %r32
.endproc'

# Determinism check: compile twice and verify byte-identical .wat and .wasm
echo "[WASM32 gate] Checking byte-identical determinism..."
DET_SRC="tests/hir_exec/15_combined_hir_pipeline.pir"
"$BIN" --target=wasm32-unknown-unknown -O2 -S "$DET_SRC" -o "$TMP_DIR/det1.wat"
"$BIN" --target=wasm32-unknown-unknown -O2 -S "$DET_SRC" -o "$TMP_DIR/det2.wat"
"$BIN" --target=wasm32-unknown-unknown -O2 -c "$DET_SRC" -o "$TMP_DIR/det1.wasm"
"$BIN" --target=wasm32-unknown-unknown -O2 -c "$DET_SRC" -o "$TMP_DIR/det2.wasm"
if ! cmp -s "$TMP_DIR/det1.wat" "$TMP_DIR/det2.wat"; then
    echo "FAIL: WASM32 WAT output is non-deterministic"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi
if ! cmp -s "$TMP_DIR/det1.wasm" "$TMP_DIR/det2.wasm"; then
    echo "FAIL: WASM32 binary output is non-deterministic"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi

echo "[WASM32 gate] Summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
