#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# WASI Preview 1 (wasm32-unknown-wasi & wasm64-unknown-wasi) verification gate:
#   1. Runs tests/wasi_exec/*.pir on BOTH wasm32-unknown-wasi and wasm64-unknown-wasi (-O0 & -O2)
#   2. Verifies ZERO "env" imports in generated WAT and binary modules
#   3. Live execution under Node.js node:wasi (preview1) verifying stdout & exit codes
#   4. Checks abort() / __pir_os_abort() exit code (134) & custom @_start preservation
#   5. Byte-identical determinism check on both targets

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_wasi.XXXXXX")"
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

echo "[WASI gate] Runtime: NODE=${NODE_BIN:-none}"

run_wasi_case() {
    triple="$1"
    f="$2"
    exp_rc="$3"
    exp_out="$4"
    base="$(basename "$f" .pir)"

    node_flags="--no-warnings"
    run_flags="--wasi --no-env"
    if [ "$triple" = "wasm64-unknown-wasi" ]; then
        node_flags="--no-warnings --experimental-wasm-memory64"
        run_flags="--wasm64 --wasi --no-env"
    fi

    for opt in -O0 -O2; do
        wat="$TMP_DIR/${triple}_${base}_${opt#-}.wat"
        wasm="$TMP_DIR/${triple}_${base}_${opt#-}.wasm"

        if ! "$BIN" --target="$triple" "$opt" -S "$f" -o "$wat" 2>"$TMP_DIR/wat.err"; then
            echo "FAIL [$triple $opt]: WAT emission failed on $f:"
            cat "$TMP_DIR/wat.err"
            FAIL=$((FAIL + 1))
            continue
        fi

        if grep -q '(import "env"' "$wat"; then
            echo "FAIL [$triple $opt]: unexpected \"env\" import in $wat:"
            grep '(import ' "$wat"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -q '(export "_start"' "$wat"; then
            echo "FAIL [$triple $opt]: missing \"_start\" export in $wat"
            FAIL=$((FAIL + 1))
            continue
        fi

        if ! "$BIN" --target="$triple" "$opt" --direct-obj -c "$f" -o "$wasm" 2>"$TMP_DIR/bin.err"; then
            echo "FAIL [$triple $opt]: binary emission failed on $f:"
            cat "$TMP_DIR/bin.err"
            FAIL=$((FAIL + 1))
            continue
        fi

        if [ -n "$NODE_BIN" ]; then
            if ! "$NODE_BIN" $node_flags tests/wasm_run.mjs --validate-only $run_flags "$wasm" 2>"$TMP_DIR/val.err"; then
                echo "FAIL [$triple $opt]: WebAssembly.validate rejected $f:"
                cat "$TMP_DIR/val.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            set +e
            "$NODE_BIN" $node_flags tests/wasm_run.mjs $run_flags "$wasm" >"$TMP_DIR/run.out" 2>"$TMP_DIR/run.err"
            got_rc=$?
            set -e

            printf '%b' "$exp_out" >"$TMP_DIR/exp.out"
            if [ "$got_rc" -ne "$exp_rc" ] || ! cmp -s "$TMP_DIR/exp.out" "$TMP_DIR/run.out"; then
                echo "FAIL [$triple $opt]: live WASI mismatch on $f (exp_rc=$exp_rc got_rc=$got_rc)"
                echo "  exp_out: $(cat "$TMP_DIR/exp.out")"
                echo "  got_out: $(cat "$TMP_DIR/run.out")"
                echo "  got_err: $(cat "$TMP_DIR/run.err")"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi

        PASS=$((PASS + 1))
    done
}

for triple in wasm32-unknown-wasi wasm64-unknown-wasi; do
    echo "[WASI gate] Running tests/wasi_exec/*.pir on $triple..."
    run_wasi_case "$triple" "tests/wasi_exec/01_start_exit_and_io.pir" 42 \
        'Hi!\nhello wasi\n0 -123456789 9876543210 -9223372036854775808\nRAW+PAL\n'
    run_wasi_case "$triple" "tests/wasi_exec/02_heap_and_mem_shims.pir" 0 \
        'WASI_HEAP_MEM_OK\n'
    run_wasi_case "$triple" "tests/wasi_exec/03_direct_wasi_preview1.pir" 7 \
        'DIRECT_WASI_P1\n'
    run_wasi_case "$triple" "tests/wasi_exec/04_wasi_void_main.pir" 0 \
        'VOID_MAIN_OK\n'

    # Check abort() / __pir_os_abort() exits 134 via proc_exit
    cat >"$TMP_DIR/wasi_abort.pir" <<'EOF'
.proc extern @abort () : void, cc "c", noreturn
.proc export @main () : i32, cc "c", nounwind
entry:
    call @abort()
    unreachable
.endproc
EOF
    run_wasi_case "$triple" "$TMP_DIR/wasi_abort.pir" 134 ''

    # Check exit() / _exit() / __pir_os_exit() exits with given status
    cat >"$TMP_DIR/wasi_exit.pir" <<'EOF'
.proc extern @__pir_os_exit (%code: i32) : void, cc "c", noreturn
.proc export @main () : i32, cc "c", nounwind
entry:
    call @__pir_os_exit(19)
    unreachable
.endproc
EOF
    run_wasi_case "$triple" "$TMP_DIR/wasi_exit.pir" 19 ''

    # Check custom user-defined @_start is preserved and NOT overwritten
    cat >"$TMP_DIR/wasi_custom_start.pir" <<'EOF'
.proc extern @proc_exit (%code: i32) : void, cc "c", noreturn
.proc export @_start () : void, cc "c", nounwind
entry:
    call @proc_exit(55)
    ret
.endproc
EOF
    run_wasi_case "$triple" "$TMP_DIR/wasi_custom_start.pir" 55 ''

    # Determinism check
    echo "[WASI gate] Checking determinism on $triple..."
    DET_SRC="tests/wasi_exec/02_heap_and_mem_shims.pir"
    "$BIN" --target="$triple" -O2 -S "$DET_SRC" -o "$TMP_DIR/det1.wat"
    "$BIN" --target="$triple" -O2 -S "$DET_SRC" -o "$TMP_DIR/det2.wat"
    "$BIN" --target="$triple" -O2 -c "$DET_SRC" -o "$TMP_DIR/det1.wasm"
    "$BIN" --target="$triple" -O2 -c "$DET_SRC" -o "$TMP_DIR/det2.wasm"
    if ! cmp -s "$TMP_DIR/det1.wat" "$TMP_DIR/det2.wat"; then
        echo "FAIL [$triple]: WASI WAT output is non-deterministic"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
    if ! cmp -s "$TMP_DIR/det1.wasm" "$TMP_DIR/det2.wasm"; then
        echo "FAIL [$triple]: WASI binary output is non-deterministic"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
done

echo "[WASI gate] Summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
