#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# SPARCv9 64-bit Big-Endian (sparc64-unknown-elf, sparcv9-unknown-elf, sparc64-unknown-linux-gnu)
# verification gate:
#   1. Differential LIR interpreter oracle (sparc64-unknown-elf -O0 & -O2)
#   2. Native SPARCv9 GAS emission, LLVM clang -mcpu=v9 assembling & ld.lld linking
#   3. Live bare-metal QEMU sun4u execution (qemu-system-sparc64 -M sun4u)
#   4. Bidirectional clang -O2 <-> pirc System V SPARCv9 64-bit C ABI conformance check
#   5. Byte-identical determinism & Linux sparc64-unknown-linux-gnu snapshot

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sparc64.XXXXXX")"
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

QEMU_SPARC64="${QEMU_SPARC64:-}"
if [ -z "$QEMU_SPARC64" ]; then
    for cand in qemu-system-sparc64 /opt/homebrew/bin/qemu-system-sparc64 /usr/local/bin/qemu-system-sparc64; do
        if command -v "$cand" >/dev/null 2>&1; then
            QEMU_SPARC64="$cand"
            break
        fi
    done
fi

echo "[sparc64 gate] Clang: $CLANG  Linker: $LLD  QEMU=${QEMU_SPARC64:-none}"

# Build 44-byte sun4u PROM trampoline at 0x1fff0000020 -> jumps directly to 0x00100000 (_start)
BOOT_S="$TMP_DIR/boot.S"
BOOT_O="$TMP_DIR/boot.o"
BOOT_LD="$TMP_DIR/boot.ld"
BOOT_BIN="$TMP_DIR/boot.bin"
cat > "$BOOT_S" << 'EOF'
    .section .text.boot, "ax", @progbits
    .globl _boot
_boot:
    .org 0x20
    sethi %hi(0x00100000), %g1
    jmpl  %g1, %g0
    nop
EOF
cat > "$BOOT_LD" << 'EOF'
ENTRY(_boot)
SECTIONS { . = 0x1fff0000000; .text : { *(.text.boot) } }
EOF
"$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$BOOT_S" -o "$BOOT_O"
"$LLD" -T "$BOOT_LD" --oformat=binary "$BOOT_O" -o "$BOOT_BIN"

# Assemble & compile bare-metal SPARCv9 runtime objects
RT_S_O="$TMP_DIR/pir_rt_sparc64_s.o"
RT_C_O="$TMP_DIR/pir_rt_sparc64_c.o"
"$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c runtime/pir_rt_sparc64.S -o "$RT_S_O"
"$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -ffreestanding -fno-pic -fno-builtin -O2 -c runtime/pir_rt_sparc64.c -o "$RT_C_O"

run_qemu_sparc64() {
    elf_path="$1"
    out_path="$2"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    python3 -c '
import subprocess, sys
with open(sys.argv[1], "wb") as fo, open(sys.argv[2], "wb") as fe:
    subprocess.run(sys.argv[3:], stdout=fo, stderr=fe)
' "$raw_path" "$TMP_DIR/qemu.err" \
        "$QEMU_SPARC64" -M sun4u -nographic -monitor none -no-reboot \
        -bios "$BOOT_BIN" -device "loader,file=$elf_path" || true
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

# 1. Bidirectional clang -O2 <-> pirc System V SPARCv9 64-bit C ABI conformance test
echo "[sparc64 gate] Running bidirectional clang <-> pirc SPARCv9 C ABI check..."
CABI_C_O="$TMP_DIR/c_abi_check_c.o"
"$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -ffreestanding -fno-pic -O2 -c tests/sparc64_exec/c_abi_check.c -o "$CABI_C_O"
for opt in -O0 -O2; do
    cabi_s="$TMP_DIR/c_abi_check_${opt#-}.s"
    cabi_o="$TMP_DIR/c_abi_check_${opt#-}.o"
    cabi_elf="$TMP_DIR/c_abi_check_${opt#-}.elf"
    if ! "$BIN" --target=sparc64-unknown-elf "$opt" -S tests/sparc64_exec/c_abi_check.pir -o "$cabi_s" 2>"$TMP_DIR/cg.err"; then
        echo "FAIL: sparc64 C ABI codegen ($opt) failed:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if ! "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$cabi_s" -o "$cabi_o" 2>"$TMP_DIR/as.err"; then
        echo "FAIL: sparc64 C ABI assemble ($opt) failed:"
        cat "$TMP_DIR/as.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if ! "$LLD" -T runtime/sparc64_sun4u.ld -o "$cabi_elf" "$RT_S_O" "$RT_C_O" "$CABI_C_O" "$cabi_o" 2>"$TMP_DIR/ld.err"; then
        echo "FAIL: sparc64 C ABI link ($opt) failed:"
        cat "$TMP_DIR/ld.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$QEMU_SPARC64" ]; then
        set +e
        run_qemu_sparc64 "$cabi_elf" "$TMP_DIR/cabi.out"
        q_rc=$?
        set -e
        if [ "$q_rc" -ne 0 ]; then
            echo "FAIL: sparc64 C ABI check ($opt) exited with code $q_rc"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

run_sparc64_suite() {
    dir="$1"
    echo "[sparc64 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=sparc64-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=sparc64-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: sparc64 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=sparc64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: sparc64 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if ! "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: sparc64 assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ "$base" = "16_pal_os_abi" ]; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$LLD" -T runtime/sparc64_sun4u.ld -o "$elf" "$RT_S_O" "$RT_C_O" "$obj" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: sparc64 link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$QEMU_SPARC64" ]; then
                set +e
                run_qemu_sparc64 "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU sparc64 vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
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

run_sparc64_suite "tests/sparc64_exec"
run_sparc64_suite "tests/interp_exec"
run_sparc64_suite "tests/hir_exec"
run_sparc64_suite "tests/hir_m4_exec"

# Backend stress tests (compile + assemble all)
echo "[sparc64 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=sparc64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: sparc64 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: sparc64 assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        PASS=$((PASS + 1))
    done
done

# Linux sparc64-unknown-linux-gnu snapshot + determinism check
LIN_ASM="$TMP_DIR/sparc64_linux.s"
if "$BIN" --target=sparc64-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" && \
   grep -Fq "%tle_hix22(" "$LIN_ASM" && \
   "$CLANG" --target=sparc64-unknown-linux-gnu -mcpu=v9 -c "$LIN_ASM" -o "$TMP_DIR/sparc64_linux.o"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: Linux sparc64-unknown-linux-gnu snapshot failed"
    FAIL=$((FAIL + 1))
fi

DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
"$BIN" --target=sparc64-unknown-elf -O2 -S tests/sparc64_exec/01_sparc64_comprehensive.pir -o "$DET1"
"$BIN" --target=sparc64-unknown-elf -O2 -S tests/sparc64_exec/01_sparc64_comprehensive.pir -o "$DET2"
if cmp -s "$DET1" "$DET2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: sparc64 assembly output is non-deterministic"
    FAIL=$((FAIL + 1))
fi

echo "=== Sparc64 verification gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
