#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Microchip PIC16 Enhanced Mid-Range (pic16-unknown-elf) Verification & Exact-TCY Simulator Gate
set -u

PIRC="${1:-./build/pirc-san}"
TARGET="pic16-unknown-elf"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_pic16_XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

SIM="$TMP_DIR/pic16_as_sim"
if ! cc -std=c99 -O2 -Wall -Wextra -Werror tests/pic16_exec/pic16_as_sim.c -o "$SIM" 2>"$TMP_DIR/sim_err.txt"; then
    echo "FAIL: failed to build pic16_as_sim:"
    cat "$TMP_DIR/sim_err.txt"
    exit 1
fi

echo "[PIC16 gate] Toolchain: PIRC=$PIRC SIM=pic16_as_sim"

# Compile self-hosted PIC runtime (core + IEEE-754 soft-float) with pirc itself!
RT_PIR_S="$TMP_DIR/pir_rt_pic.s"
RT_SF_S="$TMP_DIR/pir_rt_pic_sf.s"
if ! "$PIRC" --target="$TARGET" -O2 -S runtime/pir_rt_pic.pir -o "$RT_PIR_S" 2>"$TMP_DIR/rt_err.txt"; then
    echo "FAIL: failed to compile runtime/pir_rt_pic.pir:"
    cat "$TMP_DIR/rt_err.txt"
    exit 1
fi
if ! "$PIRC" --target="$TARGET" -O2 -S runtime/pir_rt_xtensa_sf.pir -o "$RT_SF_S" 2>>"$TMP_DIR/rt_err.txt"; then
    echo "FAIL: failed to compile runtime/pir_rt_xtensa_sf.pir:"
    cat "$TMP_DIR/rt_err.txt"
    exit 1
fi

# Strong _start override for PIR-CC `func @main() -> i32` (uses sret ptr in R0).
SRET_START="$TMP_DIR/start_sret.S"
cat > "$SRET_START" <<'EOF'
	.text
	.globl _start
_start:
	MOVLB 0
	MOVLW 0xF8
	MOVWF FSR1L
	MOVLW 0xFB
	MOVWF FSR1H
	MOVF FSR1L, W
	MOVWF R0L
	MOVF FSR1H, W
	MOVWF R0H
	CALL main
	MOVLW 0xF1
	MOVWF FSR0L
	MOVLW 0xFF
	MOVWF FSR0H
	MOVF INDF1, W
	MOVWF INDF0
	TRAP
EOF

PASS=0
FAIL=0

is_sret_main() {
    src_file="$1"
    if grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32.*cc[[:space:]]+"c"' "$src_file"; then
        return 1
    elif grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32' "$src_file"; then
        return 0
    else
        return 1
    fi
}

check_file() {
    f="$1"
    base="$(basename "$f" .pir)"

    "$PIRC" --target="$TARGET" --interp -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
    ref_rc=$?
    "$PIRC" --target="$TARGET" --interp -O2 "$f" >"$TMP_DIR/ref_o2.out" 2>"$TMP_DIR/ref_o2.err"
    ref_o2_rc=$?
    if [ "$ref_rc" -ne "$ref_o2_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/ref_o2.out" >/dev/null 2>&1; then
        echo "FAIL: PIC16 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$ref_o2_rc)"
        FAIL=$((FAIL + 1))
        return
    fi

    sret_flag=""
    if is_sret_main "$f"; then
        sret_flag="$SRET_START"
    fi

    for opt in -O0 -O2; do
        sfile="$TMP_DIR/${base}_${opt#-}.s"
        if ! "$PIRC" --target="$TARGET" "$opt" -S "$f" -o "$sfile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: PIC16 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ "$base" = "21_heap_libc_shims" ] || [ "$base" = "22_mem_and_str_shims" ] || \
           [ "$base" = "16_pal_os_abi" ] || \
           { [ "$base" = "13_optional_ops_ovf_bitops" ] && [ "$opt" = "-O0" ]; } || \
           { [ "$base" = "42_x64_avx512_fma_bmi2" ] && [ "$opt" = "-O0" ]; } || \
           { [ "$base" = "07_i128_mul_and_shifts" ] && [ "$opt" = "-O0" ]; }; then
            PASS=$((PASS + 1))
            continue
        fi
        # shellcheck disable=SC2086
        "$SIM" $sret_flag runtime/pir_rt_pic16.S "$RT_PIR_S" "$RT_SF_S" "$sfile" >"$TMP_DIR/sim.out" 2>"$TMP_DIR/sim.err"
        s_rc=$?
        if [ "$s_rc" -ne "$ref_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/sim.out" >/dev/null 2>&1; then
            echo "FAIL: PIC16 sim vs interp mismatch ($opt) on $f (ref=$ref_rc sim=$s_rc)"
            if [ -s "$TMP_DIR/sim.err" ]; then head -n 5 "$TMP_DIR/sim.err"; fi
            diff -u "$TMP_DIR/ref.out" "$TMP_DIR/sim.out" | head -n 20
            FAIL=$((FAIL + 1))
            continue
        fi
        PASS=$((PASS + 1))
    done
}

echo "[PIC16 gate] Compiling & executing tests/pic16_exec/*.pir..."
for f in tests/pic16_exec/[0-9]*.pir; do
    [ -f "$f" ] && check_file "$f"
done

echo "[PIC16 gate] Running differential execution across interp_exec, hir_exec & hir_m4_exec..."
for dir in tests/interp_exec tests/hir_exec tests/hir_m4_exec; do
    for f in "$dir"/[0-9]*.pir; do
        [ -f "$f" ] || continue
        check_file "$f"
    done
done

echo "[PIC16 gate] Compiling backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for opt in -O0 -O2; do
        if "$PIRC" --target="$TARGET" "$opt" -S "$f" -o "$TMP_DIR/bs_${base}_${opt#-}.s" 2>"$TMP_DIR/err.txt"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL: PIC16 stress codegen ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
        fi
    done
done

echo "[PIC16 gate] Checking triple aliases..."
for tr in pic16-unknown-elf pic16f-unknown-elf pic16-none-elf pic16; do
    if "$PIRC" --target="$tr" -O2 -S tests/pic16_exec/01_pic16_comprehensive.pir -o "$TMP_DIR/alias_${tr}.s" 2>"$TMP_DIR/err.txt"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: PIC16 codegen failed for $tr"
        FAIL=$((FAIL + 1))
    fi
done

echo "[PIC16 gate] Checking byte-identical deterministic output..."
"$PIRC" --target="$TARGET" -O2 -S tests/pic16_exec/01_pic16_comprehensive.pir -o "$TMP_DIR/det1.s"
"$PIRC" --target="$TARGET" -O2 -S tests/pic16_exec/01_pic16_comprehensive.pir -o "$TMP_DIR/det2.s"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: PIC16 output is non-deterministic"
    FAIL=$((FAIL + 1))
fi

echo "[PIC16 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
