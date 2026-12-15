#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Intel 8051 / MCS-51 (i8051-unknown-elf) Verification & Live Differential Gate:
#   1. Differential LIR interpreter oracle (i8051-unknown-elf -O0 vs -O2)
#   2. Native MCS-51 assembly emission, two-pass MCS-51 assembling & GC linking
#   3. Live bytecode execution on exact Intel MCS-51 Machine-Cycle simulator
#   4. Triple aliases & byte-identical determinism

set -eu

BIN="${1:-./build/pirc-san}"
TARGET="i8051-unknown-elf"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_i8051.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

# Compile strict-C99 MCS-51 assembler + GC linker + exact cycle simulator
SIM="$TMP_DIR/i8051_as_sim"
cc -std=c99 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    tests/i8051_exec/i8051_as_sim.c -o "$SIM"

echo "[I8051 gate] Toolchain: PIRC=$BIN SIM=i8051_as_sim"

# Compile self-hosted PIR 8051 runtimes (core + IEEE-754 soft-float) with pirc itself!
RT_PIR_S="$TMP_DIR/pir_rt_i8051.s"
RT_SF_S="$TMP_DIR/pir_rt_i8051_sf.s"
if ! "$BIN" --target="$TARGET" -O2 -S runtime/pir_rt_i8051.pir -o "$RT_PIR_S" 2>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile runtime/pir_rt_i8051.pir:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi
# Use release pirc if present for compiling the 5000-line soft-float library quickly, else $BIN
SF_PIRC="$BIN"
if [ -x ./build/pirc ]; then
    SF_PIRC="./build/pirc"
fi
if ! "$SF_PIRC" --target="$TARGET" -O2 -S runtime/pir_rt_xtensa_sf.pir -o "$RT_SF_S" 2>>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile soft-float runtime for i8051:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi

# Generate strong override stub for PIR-CC `func @main(...) -> i32` (uses hidden sret ptr in r0)
SRET_STUB="$TMP_DIR/call_main_sret.s"
cat > "$SRET_STUB" <<'EOF'
	.text
	.globl __pir_i8051_call_main
	.type __pir_i8051_call_main, @function
__pir_i8051_call_main:
	; Allocate 4-byte sret buffer on SPX, pass pointer in r0 (R0:R1), call main, load [SPX] -> R0:R1
	MOV A, 0x0C
	ADD A, #0xFC
	MOV 0x0C, A
	MOV R0, A
	MOV A, 0x0D
	ADDC A, #0xFF
	MOV 0x0D, A
	MOV R1, A
	MOV R2, #0
	MOV R3, #0
	LCALL main
	MOV DPL, 0x0C
	MOV DPH, 0x0D
	MOVX A, @DPTR
	MOV R0, A
	INC DPTR
	MOVX A, @DPTR
	MOV R1, A
	MOV A, 0x0C
	ADD A, #4
	MOV 0x0C, A
	MOV A, 0x0D
	ADDC A, #0
	MOV 0x0D, A
	RET
	.size __pir_i8051_call_main, .-__pir_i8051_call_main
EOF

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

run_i8051_suite() {
    dir="$1"
    echo "[I8051 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        set +e
        "$BIN" --interp --target="$TARGET" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        sret_arg=""
        if is_sret_main "$f"; then
            sret_arg="$SRET_STUB"
        fi

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target="$TARGET" -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: I8051 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: I8051 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # 21_heap_libc_shims & 22_mem_and_str_shims declare 64-bit size_t vs 16-bit target size_t;
            # 16_pal_os_abi tests POSIX host OS PAL; huge unoptimized -O0 tests that exceed 64 KiB
            # classic MCS-51 CODE ROM are verified with --assemble-only at -O0 and live-executed at -O2.
            if [ "$base" = "21_heap_libc_shims" ] || [ "$base" = "22_mem_and_str_shims" ] || \
               [ "$base" = "16_pal_os_abi" ] || [ "$base" = "42_x64_avx512_fma_bmi2" ] || \
               { [ "$opt" = "-O0" ] && { [ "$base" = "13_optional_ops_ovf_bitops" ] || \
                 [ "$base" = "07_i128_mul_and_shifts" ] || \
                 [ "$base" = "30_v1_m5_math_bitops_sat_exec" ] || \
                 [ "$base" = "17_v1_m3_multiret_and_attrs" ]; }; }; then
                if ! "$SIM" --assemble-only "$asm" 2>"$TMP_DIR/as.err"; then
                    echo "FAIL: I8051 assemble-only ($opt) failed on $f:"
                    cat "$TMP_DIR/as.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                PASS=$((PASS + 1))
                continue
            fi

            set +e
            if [ -n "$sret_arg" ]; then
                "$SIM" --max-steps 80000000 runtime/pir_rt_i8051.S "$sret_arg" "$RT_PIR_S" "$RT_SF_S" "$asm" \
                    >"$TMP_DIR/sim.out" 2>"$TMP_DIR/sim.err"
            else
                "$SIM" --max-steps 80000000 runtime/pir_rt_i8051.S "$RT_PIR_S" "$RT_SF_S" "$asm" \
                    >"$TMP_DIR/sim.out" 2>"$TMP_DIR/sim.err"
            fi
            s_rc=$?
            set -e

            if [ "$s_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/sim.out"; then
                echo "FAIL: I8051 sim vs interp mismatch ($opt) on $f (ref=$ref_rc sim=$s_rc)"
                if [ -s "$TMP_DIR/sim.err" ]; then
                    echo "  sim_err: $(head -n 5 "$TMP_DIR/sim.err")"
                fi
                echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                echo "  sim_out: $(cat "$TMP_DIR/sim.out" 2>/dev/null || true)"
                FAIL=$((FAIL + 1))
                continue
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_i8051_suite "tests/i8051_exec"
run_i8051_suite "tests/interp_exec"
run_i8051_suite "tests/hir_exec"
run_i8051_suite "tests/hir_m4_exec"

# Backend stress tests (compile + assemble all)
echo "[I8051 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: I8051 stress codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$SIM" --assemble-only "$asm" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: I8051 stress assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        PASS=$((PASS + 1))
    done
done

# Triple aliases check
echo "[I8051 gate] Checking triple aliases..."
for tr in i8051-unknown-elf mcs51-unknown-elf 8051-unknown-elf i8051 mcs51 8051; do
    if "$BIN" --target="$tr" -O2 -S tests/i8051_exec/01_i8051_comprehensive.pir -o "$TMP_DIR/alias_${tr}.s" 2>"$TMP_DIR/cg.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: codegen failed for triple $tr:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
    fi
done

# Byte-identical determinism check
echo "[I8051 gate] Checking byte-identical deterministic MCS-51 assembly emission..."
"$BIN" --target="$TARGET" -O2 -S tests/i8051_exec/01_i8051_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target="$TARGET" -O2 -S tests/i8051_exec/01_i8051_comprehensive.pir -o "$TMP_DIR/det2.s"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic MCS-51 assembly output"
    diff -u "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"
    FAIL=$((FAIL + 1))
fi

echo "[I8051 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
