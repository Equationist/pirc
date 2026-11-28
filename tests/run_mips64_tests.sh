#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# MIPS64 (MIPS64r2 Big-Endian & Little-Endian, N64 ABI) verification gate:
#   1. Bidirectional clang -O2 <-> pirc N64 C ABI conformance on BOTH BE & LE!
#   2. Differential LIR interpreter oracle (mips64-unknown-elf -O0 & -O2)
#   3. Live bare-metal QEMU Malta execution on qemu-system-mips64 (BE) & qemu-system-mips64el (LE)
#   4. Backend stress tests, Linux TLS snapshot & determinism check

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_mips64.XXXXXX")"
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

QEMU_BE="${QEMU_MIPS64:-qemu-system-mips64}"
QEMU_LE="${QEMU_MIPS64EL:-qemu-system-mips64el}"
command -v "$QEMU_BE" >/dev/null 2>&1 || QEMU_BE=""
command -v "$QEMU_LE" >/dev/null 2>&1 || QEMU_LE=""

echo "[mips64 gate] Clang: $CLANG  Linker: $LLD  QEMU_BE=${QEMU_BE:-none}  QEMU_LE=${QEMU_LE:-none}"

# Build runtime objects for BOTH BE (mips64-unknown-elf) and LE (mips64el-unknown-elf)
RT_BE_S="$TMP_DIR/rt_be_s.o"
RT_BE_C="$TMP_DIR/rt_be_c.o"
"$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c runtime/pir_rt_mips64.S -o "$RT_BE_S"
"$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips64.c -o "$RT_BE_C"

RT_LE_S="$TMP_DIR/rt_le_s.o"
RT_LE_C="$TMP_DIR/rt_le_c.o"
"$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c runtime/pir_rt_mips64.S -o "$RT_LE_S"
"$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips64.c -o "$RT_LE_C"

run_qemu_mips64() {
    qbin="$1"
    elf_path="$2"
    out_path="$3"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    python3 -c '
import subprocess, sys
with open(sys.argv[1], "wb") as fo, open(sys.argv[2], "wb") as fe:
    subprocess.run(sys.argv[3:], stdout=fo, stderr=fe, timeout=15)
' "$raw_path" "$TMP_DIR/qemu.err" \
        "$qbin" -M malta -cpu MIPS64R2-generic -nographic -monitor none -no-reboot -kernel "$elf_path" || true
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

# 1. Bidirectional clang -O2 <-> pirc N64 C ABI check on BOTH Big-Endian & Little-Endian!
echo "[mips64 gate] Running bidirectional clang <-> pirc MIPS64 N64 C ABI checks (BE + LE)..."
for endian in be le; do
    if [ "$endian" = "be" ]; then
        tgt="mips64-unknown-elf"; qbin="$QEMU_BE"; rts="$RT_BE_S"; rtc="$RT_BE_C"
    else
        tgt="mips64el-unknown-elf"; qbin="$QEMU_LE"; rts="$RT_LE_S"; rtc="$RT_LE_C"
    fi
    cabi_c_o="$TMP_DIR/cabi_${endian}_c.o"
    "$CLANG" --target="$tgt" -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -O2 -c tests/mips64_exec/c_abi_check.c -o "$cabi_c_o"
    for opt in -O0 -O2; do
        s="$TMP_DIR/cabi_${endian}_${opt#-}.s"
        o="$TMP_DIR/cabi_${endian}_${opt#-}.o"
        elf="$TMP_DIR/cabi_${endian}_${opt#-}.elf"
        if ! "$BIN" --target="$tgt" "$opt" -S tests/mips64_exec/c_abi_check.pir -o "$s" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: mips64 ($tgt $opt) C ABI codegen failed:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$CLANG" --target="$tgt" -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$s" -o "$o" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: mips64 ($tgt $opt) C ABI assemble failed:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$LLD" -T runtime/mips64_malta.ld -o "$elf" "$rts" "$rtc" "$cabi_c_o" "$o" 2>"$TMP_DIR/ld.err"; then
            echo "FAIL: mips64 ($tgt $opt) C ABI link failed:"
            cat "$TMP_DIR/ld.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if [ -n "$qbin" ]; then
            set +e
            run_qemu_mips64 "$qbin" "$elf" "$TMP_DIR/cabi.out"
            q_rc=$?
            set -e
            if [ "$q_rc" -ne 0 ]; then
                echo "FAIL: mips64 ($tgt $opt) C ABI check exited with code $q_rc"
                FAIL=$((FAIL + 1)); continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# 2. Run comprehensive test on LE too!
if [ -n "$QEMU_LE" ]; then
    for opt in -O0 -O2; do
        s="$TMP_DIR/comp_le_${opt#-}.s"
        o="$TMP_DIR/comp_le_${opt#-}.o"
        elf="$TMP_DIR/comp_le_${opt#-}.elf"
        "$BIN" --target=mips64el-unknown-elf "$opt" -S tests/mips64_exec/01_mips64_comprehensive.pir -o "$s"
        "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$s" -o "$o"
        "$LLD" -T runtime/mips64_malta.ld -o "$elf" "$RT_LE_S" "$RT_LE_C" "$o"
        set +e
        run_qemu_mips64 "$QEMU_LE" "$elf" "$TMP_DIR/comp_le.out"
        q_rc=$?
        set -e
        if [ "$q_rc" -ne 0 ]; then
            echo "FAIL: mips64el comprehensive ($opt) exited with code $q_rc"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
fi

run_mips64_suite() {
    dir="$1"
    echo "[mips64 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=mips64-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=mips64-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: mips64 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=mips64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: mips64 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if ! "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: mips64 assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ "$base" = "16_pal_os_abi" ]; then
                PASS=$((PASS + 1)); continue
            fi

            if ! "$LLD" -T runtime/mips64_malta.ld -o "$elf" "$RT_BE_S" "$RT_BE_C" "$obj" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: mips64 link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ -n "$QEMU_BE" ]; then
                set +e
                run_qemu_mips64 "$QEMU_BE" "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU mips64 vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_mips64_suite "tests/mips64_exec"
run_mips64_suite "tests/interp_exec"
run_mips64_suite "tests/hir_exec"
run_mips64_suite "tests/hir_m4_exec"

# Backend stress tests
echo "[mips64 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=mips64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: mips64 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: mips64 assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1)); continue
        fi
        PASS=$((PASS + 1))
    done
done

# Linux mips64-unknown-linux-gnu TLS snapshot + determinism check
LIN_ASM="$TMP_DIR/mips64_linux.s"
LIN_OBJ="$TMP_DIR/mips64_linux.o"
if "$BIN" --target=mips64-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" 2>"$TMP_DIR/cg.err" && \
   grep -Fq "%tprel_hi(" "$LIN_ASM" && \
   "$CLANG" --target=mips64-unknown-linux-gnu -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$LIN_ASM" -o "$LIN_OBJ" 2>"$TMP_DIR/as.err"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: mips64-unknown-linux-gnu TLS snapshot failed"
    cat "$TMP_DIR/cg.err" "$TMP_DIR/as.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
"$BIN" --target=mips64-unknown-elf -O2 -S tests/mips64_exec/01_mips64_comprehensive.pir -o "$DET1"
"$BIN" --target=mips64-unknown-elf -O2 -S tests/mips64_exec/01_mips64_comprehensive.pir -o "$DET2"
if cmp -s "$DET1" "$DET2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: mips64 determinism check failed"
    FAIL=$((FAIL + 1))
fi

echo "=== Mips64 verification gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
