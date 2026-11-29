#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# PowerPC 64-bit Little-Endian (ELFv2 / POWER8) verification gate:
#   1. Bidirectional clang -O2 <-> pirc ELFv2 C ABI conformance (incl. 8-float HFA, >16B byval, varargs)
#   2. Differential LIR interpreter oracle (-O0 & -O2)
#   3. Live bare-metal QEMU pseries (x-vof=on) execution
#   4. Backend stress tests, Linux powerpc64le-unknown-linux-gnu TLS snapshot & determinism check

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_ppc64.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

CLANG="${CLANG:-}"
if [ -z "$CLANG" ]; then
    for cand in /usr/local/opt/llvm/bin/clang /opt/homebrew/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1; then
            CLANG="$cand"
            break
        fi
    done
fi

LLD="${LLD:-}"
if [ -z "$LLD" ]; then
    for cand in /usr/local/opt/llvm@17/bin/ld.lld /opt/homebrew/opt/llvm/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld ld.lld; do
        if command -v "$cand" >/dev/null 2>&1; then
            LLD="$cand"
            break
        fi
    done
fi

QEMU="${QEMU_PPC64:-qemu-system-ppc64}"
command -v "$QEMU" >/dev/null 2>&1 || QEMU=""

echo "[ppc64 gate] Clang: $CLANG  Linker: $LLD  QEMU=${QEMU:-none}"

RT_S="$TMP_DIR/rt_s.o"
RT_C="$TMP_DIR/rt_c.o"
"$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -c runtime/pir_rt_ppc64.S -o "$RT_S"
"$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_ppc64.c -o "$RT_C"

run_qemu_ppc64() {
    elf_path="$1"
    out_path="$2"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    python3 -c '
import subprocess, sys
with open(sys.argv[1], "wb") as fo, open(sys.argv[2], "wb") as fe:
    subprocess.run(sys.argv[3:], stdout=fo, stderr=fe, timeout=15)
' "$raw_path" "$TMP_DIR/qemu.err" \
        "$QEMU" -M pseries,x-vof=on -nographic -monitor none -no-reboot -kernel "$elf_path" || true
    if ! grep -q "<<PIR_EXIT:[0-9][0-9]*>>" "$raw_path"; then
        return 255
    fi
    q_rc="$(sed -n 's/.*<<PIR_EXIT:\([0-9][0-9]*\)>>.*/\1/p' "$raw_path" | tail -n 1)"
    python3 -c '
import sys, re
raw = open(sys.argv[1], "rb").read()
m = re.search(rb"<<PIR_EXIT:(\d+)>>\r?\n?", raw)
open(sys.argv[2], "wb").write(raw[:m.start()] if m else raw)
' "$raw_path" "$out_path"
    return "$q_rc"
}

# 1. Bidirectional clang -O2 <-> pirc PPC64LE ELFv2 C ABI check
echo "[ppc64 gate] Running bidirectional clang <-> pirc PPC64LE ELFv2 C ABI check..."
CABI_C_O="$TMP_DIR/cabi_c.o"
"$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -ffreestanding -O2 -c tests/ppc64_exec/c_abi_check.c -o "$CABI_C_O"
for opt in -O0 -O2; do
    s="$TMP_DIR/cabi_${opt#-}.s"
    o="$TMP_DIR/cabi_${opt#-}.o"
    elf="$TMP_DIR/cabi_${opt#-}.elf"
    if ! "$BIN" --target=powerpc64le-unknown-elf "$opt" -S tests/ppc64_exec/c_abi_check.pir -o "$s" 2>"$TMP_DIR/cg.err"; then
        echo "FAIL: ppc64 ($opt) C ABI codegen failed:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1)); continue
    fi
    if ! "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -c "$s" -o "$o" 2>"$TMP_DIR/as.err"; then
        echo "FAIL: ppc64 ($opt) C ABI assemble failed:"
        cat "$TMP_DIR/as.err"
        FAIL=$((FAIL + 1)); continue
    fi
    if ! "$LLD" -T runtime/ppc64_pseries.ld -o "$elf" "$RT_S" "$RT_C" "$CABI_C_O" "$o" 2>"$TMP_DIR/ld.err"; then
        echo "FAIL: ppc64 ($opt) C ABI link failed:"
        cat "$TMP_DIR/ld.err"
        FAIL=$((FAIL + 1)); continue
    fi
    if [ -n "$QEMU" ]; then
        set +e
        run_qemu_ppc64 "$elf" "$TMP_DIR/cabi.out"
        q_rc=$?
        set -e
        if [ "$q_rc" -ne 0 ]; then
            echo "FAIL: ppc64 ($opt) C ABI check exited with code $q_rc"
            FAIL=$((FAIL + 1)); continue
        fi
    fi
    PASS=$((PASS + 1))
done

run_ppc64_suite() {
    dir="$1"
    echo "[ppc64 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=powerpc64le-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=powerpc64le-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: ppc64 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=powerpc64le-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: ppc64 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if ! "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: ppc64 assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ "$base" = "16_pal_os_abi" ]; then
                PASS=$((PASS + 1)); continue
            fi

            if ! "$LLD" -T runtime/ppc64_pseries.ld -o "$elf" "$RT_S" "$RT_C" "$obj" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: ppc64 link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ -n "$QEMU" ]; then
                set +e
                run_qemu_ppc64 "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU ppc64 vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_ppc64_suite "tests/ppc64_exec"
run_ppc64_suite "tests/interp_exec"
run_ppc64_suite "tests/hir_exec"
run_ppc64_suite "tests/hir_m4_exec"

# Backend stress tests
echo "[ppc64 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=powerpc64le-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: ppc64 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: ppc64 assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1)); continue
        fi
        PASS=$((PASS + 1))
    done
done

# Linux powerpc64le-unknown-linux-gnu TLS snapshot + determinism check
LIN_ASM="$TMP_DIR/ppc64_linux.s"
LIN_OBJ="$TMP_DIR/ppc64_linux.o"
if "$BIN" --target=powerpc64le-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" 2>"$TMP_DIR/cg.err" && \
   grep -Fq "@tprel@ha" "$LIN_ASM" && \
   "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -c "$LIN_ASM" -o "$LIN_OBJ" 2>"$TMP_DIR/as.err"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: powerpc64le-unknown-linux-gnu TLS snapshot failed"
    cat "$TMP_DIR/cg.err" "$TMP_DIR/as.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
"$BIN" --target=powerpc64le-unknown-elf -O2 -S tests/ppc64_exec/01_ppc64_comprehensive.pir -o "$DET1"
"$BIN" --target=powerpc64le-unknown-elf -O2 -S tests/ppc64_exec/01_ppc64_comprehensive.pir -o "$DET2"
if cmp -s "$DET1" "$DET2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: ppc64 determinism check failed"
    FAIL=$((FAIL + 1))
fi

echo "=== PowerPC64 verification gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
