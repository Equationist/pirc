#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# WebAssembly 64-bit / Memory64 (wasm64-unknown-unknown) backend verification gate:
#   1. Dedicated WASM64 smoke suite (tests/wasm64_exec/*.pir)
#   2. Full differential tests/interp_exec & tests/hir_exec suites vs pirc --interp (-O0 & -O2)
#   3. Spec validation (WebAssembly.validate with --experimental-wasm-memory64) & live V8 execution
#   4. Indirect call high-bit trap safety check (fn ptr > 0xFFFFFFFF traps on null slot 0)
#   5. Byte-identical determinism check on both .wat and .wasm outputs

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_wasm64.XXXXXX")"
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

echo "[WASM64 gate] Runtime: NODE=${NODE_BIN:-none}"

# Tests requiring native setjmp/longjmp exception unwinding or platform-specific C shims
is_validate_only() {
    case "$1" in
        16_pal_os_abi|audit_c1_obj_layout_and_relocs|audit_c2_arm64_macho_jt)
            return 0 ;;
        *)
            return 1 ;;
    esac
}

run_wasm64_suite() {
    dir="$1"
    echo "[WASM64 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        # Skip target-specific files containing inline/naked assembly
        if grep -qE '(^[[:space:]]*\.asm([[:space:]]|$)|^\.proc.*,[[:space:]]*naked([^A-Za-z0-9_]|$))' "$f"; then
            continue
        fi

        # Reference interpreter run on wasm64 target (-O0)
        set +e
        "$BIN" --interp --target=wasm64-unknown-unknown -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=wasm64-unknown-unknown -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: WASM64 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            wat="$TMP_DIR/${base}_${opt#-}.wat"
            wasm="$TMP_DIR/${base}_${opt#-}.wasm"

            if ! "$BIN" --target=wasm64-unknown-unknown "$opt" -S "$f" -o "$wat" 2>"$TMP_DIR/wat.err"; then
                echo "FAIL: WASM64 WAT emission ($opt) failed on $f:"
                cat "$TMP_DIR/wat.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! grep -q '(memory (;0;) i64 ' "$wat"; then
                echo "FAIL: WASM64 WAT missing '(memory (;0;) i64 ...)' on $f"
                FAIL=$((FAIL + 1))
                continue
            fi

            if ! "$BIN" --target=wasm64-unknown-unknown "$opt" --direct-obj -c "$f" -o "$wasm" 2>"$TMP_DIR/bin.err"; then
                echo "FAIL: WASM64 binary emission ($opt) failed on $f:"
                cat "$TMP_DIR/bin.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$NODE_BIN" ]; then
                if ! "$NODE_BIN" --experimental-wasm-memory64 tests/wasm_run.mjs --validate-only --wasm64 "$wasm" 2>"$TMP_DIR/val.err"; then
                    echo "FAIL: WebAssembly.validate (memory64) rejected $f ($opt):"
                    cat "$TMP_DIR/val.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi

                if ! is_validate_only "$base" && ! grep -q '"__pir_setjmp"' "$wat" && [ "$ref_rc" -ne 1 ] && [ "$ref_rc" -ne 134 ]; then
                    set +e
                    "$NODE_BIN" --experimental-wasm-memory64 tests/wasm_run.mjs --wasm64 "$wasm" >"$TMP_DIR/run.out" 2>"$TMP_DIR/run.err"
                    run_rc=$?
                    set -e
                    if [ "$run_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/run.out"; then
                        echo "FAIL: WASM64 live V8 mismatch on $f ($opt): ref_rc=$ref_rc wasm_rc=$run_rc"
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

run_wasm64_suite tests/wasm64_exec
run_wasm64_suite tests/interp_exec
run_wasm64_suite tests/hir_exec

# Verify call_indirect high-bit trap safety: setting bit 32 on a valid function pointer
# must clamp to slot 0 and trap instead of silently aliasing the low 32-bit table slot!
echo "[WASM64 gate] Checking call_indirect high-bit trap safety..."
cat >"$TMP_DIR/highbit_trap.pir" <<'EOF'
.target "wasm64-unknown-unknown"
.sig @Fn () : i32, cc "c"
.proc @target () : i32, cc "c", noinline
entry:
    ret 0
.endproc
.proc export @main () : i32, cc "c", nounwind
entry:
    %p = addr @target
    %i = ptrtoint.i64 %p
    %hi = const.i64 4294967296
    %bad_i = or.i64 %i, %hi
    %bad_p = inttoptr.ptr %bad_i
    %r = call_indirect @Fn, %bad_p()
    ret %r
.endproc
EOF
for opt in -O0 -O2; do
    hb_wasm="$TMP_DIR/highbit_${opt#-}.wasm"
    if ! "$BIN" --target=wasm64-unknown-unknown "$opt" --direct-obj -c "$TMP_DIR/highbit_trap.pir" -o "$hb_wasm" 2>"$TMP_DIR/hb.err"; then
        echo "FAIL: WASM64 high-bit trap compile ($opt) failed:"
        cat "$TMP_DIR/hb.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$NODE_BIN" ]; then
        set +e
        "$NODE_BIN" --experimental-wasm-memory64 tests/wasm_run.mjs --wasm64 "$hb_wasm" >"$TMP_DIR/hb.out" 2>"$TMP_DIR/hb.err"
        hb_rc=$?
        set -e
        if [ "$hb_rc" -ne 132 ]; then
            echo "FAIL: WASM64 high-bit call_indirect ($opt) returned $hb_rc instead of trapping (132)!"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

# Determinism check: compile twice and verify byte-identical .wat and .wasm
echo "[WASM64 gate] Checking byte-identical determinism..."
DET_SRC="tests/hir_exec/15_combined_hir_pipeline.pir"
"$BIN" --target=wasm64-unknown-unknown -O2 -S "$DET_SRC" -o "$TMP_DIR/det1.wat"
"$BIN" --target=wasm64-unknown-unknown -O2 -S "$DET_SRC" -o "$TMP_DIR/det2.wat"
"$BIN" --target=wasm64-unknown-unknown -O2 -c "$DET_SRC" -o "$TMP_DIR/det1.wasm"
"$BIN" --target=wasm64-unknown-unknown -O2 -c "$DET_SRC" -o "$TMP_DIR/det2.wasm"
if ! cmp -s "$TMP_DIR/det1.wat" "$TMP_DIR/det2.wat"; then
    echo "FAIL: WASM64 WAT output is non-deterministic"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi
if ! cmp -s "$TMP_DIR/det1.wasm" "$TMP_DIR/det2.wasm"; then
    echo "FAIL: WASM64 binary output is non-deterministic"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi

echo "[WASM64 gate] Summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
