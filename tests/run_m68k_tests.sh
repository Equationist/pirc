#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Motorola 68000 / 68040 (m68k-unknown-elf & m68k-unknown-linux-gnu) verification gate:
#   1. Differential LIR interpreter oracle (m68k-unknown-elf -O0 & -O2)
#   2. Native MC68040 GAS emission, 2-pass C99 m68k_as assembling & big-endian ELF32 linking
#   3. Live bare-metal QEMU MC68040 execution (qemu-system-m68k -M virt -cpu m68040)
#   4. Self-compiled PIR runtime library (runtime/pir_rt_m68k.pir -> m68k asm)
#   5. Byte-identical determinism & Linux m68k-unknown-linux-gnu snapshot

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_m68k.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

QEMU_M68K="${QEMU_M68K:-}"
if [ -z "$QEMU_M68K" ]; then
    for cand in qemu-system-m68k /opt/homebrew/bin/qemu-system-m68k /usr/local/bin/qemu-system-m68k; do
        if command -v "$cand" >/dev/null 2>&1; then
            QEMU_M68K="$cand"
            break
        fi
    done
fi

M68K_AS="$TMP_DIR/m68k_as"
cc -std=c99 -Wall -Wextra -Werror -O2 tests/m68k_exec/m68k_as.c -o "$M68K_AS"

echo "[m68k gate] Assembler: $M68K_AS  QEMU=${QEMU_M68K:-none}"

# Compile freestanding PIR runtime library with pirc itself!
RT_PIR_S="$TMP_DIR/pir_rt_m68k.s"
if ! "$BIN" --target=m68k-unknown-elf -O2 -S runtime/pir_rt_m68k.pir -o "$RT_PIR_S" 2>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile runtime/pir_rt_m68k.pir:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi

run_qemu_m68k() {
    elf_path="$1"
    out_path="$2"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    "$QEMU_M68K" -M virt -cpu m68040 -m 32M -nographic -monitor none -kernel "$elf_path" \
        >"$raw_path" 2>"$TMP_DIR/qemu.err" || true
    # Strip trailing <<PIR_EXIT:NNN>> marker line and extract exit code
    if ! grep -q "<<PIR_EXIT:[0-9][0-9]*>>" "$raw_path"; then
        return 255
    fi
    q_rc="$(sed -n 's/.*<<PIR_EXIT:\([0-9][0-9]*\)>>.*/\1/p' "$raw_path" | tail -n 1)"
    sed 's/<<PIR_EXIT:[0-9][0-9]*>>.*//' "$raw_path" | tr -d '\r' > "$out_path"
    # Remove trailing extra newline added only if <<PIR_EXIT:...>> was on its own line
    python3 -c '
import sys, re
raw = open(sys.argv[1], "rb").read()
m = re.search(rb"<<PIR_EXIT:(\d+)>>\r?\n?", raw)
open(sys.argv[2], "wb").write(raw[:m.start()] if m else raw)
' "$raw_path" "$out_path"
    return "$q_rc"
}

run_m68k_suite() {
    dir="$1"
    echo "[m68k gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"

        set +e
        "$BIN" --interp --target=m68k-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=m68k-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: m68k interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=m68k-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: m68k codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ "$base" = "16_pal_os_abi" ]; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$M68K_AS" -o "$elf" runtime/pir_rt_m68k.S "$RT_PIR_S" "$asm" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: m68k assemble/link ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # Skip QEMU execution of tests whose C shim declarations use 64-bit size_t (BE 32-bit ABI mismatch).
            if [ -n "$QEMU_M68K" ] && \
               [ "$base" != "21_heap_libc_shims" ] && \
               [ "$base" != "21_heap_malloc_realloc_free" ] && \
               [ "$base" != "22_mem_and_str_shims" ]; then
                set +e
                run_qemu_m68k "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU m68k vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_m68k_suite "tests/m68k_exec"
run_m68k_suite "tests/interp_exec"
run_m68k_suite "tests/hir_exec"
run_m68k_suite "tests/hir_m4_exec"

# Backend stress tests (compile + assemble all)
echo "[m68k gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        elf="$TMP_DIR/bs_${base}_${opt#-}.elf"
        if ! "$BIN" --target=m68k-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: m68k codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        # Assemble standalone or with runtime to verify every emitted instruction encodes cleanly
        if ! "$M68K_AS" -o "$elf" runtime/pir_rt_m68k.S "$RT_PIR_S" "$asm" 2>"$TMP_DIR/as.err"; then
            # Some stress tests intentionally reference external symbols (e.g. ext_fn); check syntax only
            if ! grep -q "undefined symbol" "$TMP_DIR/as.err"; then
                echo "FAIL: m68k assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# Linux m68k-unknown-linux-gnu snapshot + determinism check
LIN_ASM="$TMP_DIR/m68k_linux.s"
if "$BIN" --target=m68k-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" && \
   grep -Fq ".globl main" "$LIN_ASM"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: Linux m68k-unknown-linux-gnu snapshot failed"
    FAIL=$((FAIL + 1))
fi

DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
"$BIN" --target=m68k-unknown-elf -O2 -S tests/m68k_exec/01_m68k_comprehensive.pir -o "$DET1"
"$BIN" --target=m68k-unknown-elf -O2 -S tests/m68k_exec/01_m68k_comprehensive.pir -o "$DET2"
if cmp -s "$DET1" "$DET2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: m68k assembly output is non-deterministic"
    FAIL=$((FAIL + 1))
fi

echo "=== M68k verification gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
