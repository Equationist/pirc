#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Microchip PIC24 (pic24-unknown-elf, 16-bit Little-Endian, 24-bit Harvard ISA)
# Verification & Live Instruction-Level Simulator Differential Gate:
#   1. Differential LIR interpreter oracle (pic24-unknown-elf -O0 vs -O2)
#   2. Direct ELF32 (EM_DSPIC=118, LE) emission (-c) + pirld (--gc-sections) linking
#   3. Live bare-metal 24-bit PIC24 CPU simulation (pic24_sim) vs --interp
#   4. Text assembly emission (-S), backend_stress, triple aliases, & byte-identical determinism

set -eu

BIN="${1:-./build/pirc-san}"
LD_BIN="${2:-./build/pirld}"
TARGET="pic24-unknown-elf"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_pic24.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

# Build strict-C99 PIC24 24-bit CPU simulator + ELF32 CRT emitter
PIC24_SIM="$TMP_DIR/pic24_sim"
cc -std=c99 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
    tests/pic24_exec/pic24_sim.c -o "$PIC24_SIM"

echo "[PIC24 gate] Toolchain: PIRC=$BIN LD=$LD_BIN SIM=$PIC24_SIM"

# Emit the 3 PIC24 CRT startup object variants (i16 main, C-CC i32 main, PIR-CC sret i32 main)
CRT_I16="$TMP_DIR/crt_i16.o"
CRT_I32="$TMP_DIR/crt_i32.o"
CRT_SRET="$TMP_DIR/crt_sret.o"
"$PIC24_SIM" --emit-crt --i16  "$CRT_I16"
"$PIC24_SIM" --emit-crt --i32  "$CRT_I32"
"$PIC24_SIM" --emit-crt --sret "$CRT_SRET"

# Compile shared 16-bit MCU runtime (core + IEEE-754 soft-float) directly to ELF32 .o with pirc!
RT_PIR_O="$TMP_DIR/pir_rt_mcu16.o"
RT_SF_O="$TMP_DIR/pir_rt_pic24_sf.o"
if ! "$BIN" --target="$TARGET" -O2 -c runtime/pir_rt_mcu16.pir -o "$RT_PIR_O" 2>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile runtime/pir_rt_mcu16.pir for pic24:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi
SF_PIRC="$BIN"
if [ -x ./build/pirc ]; then
    SF_PIRC="./build/pirc"
fi
if ! "$SF_PIRC" --target="$TARGET" -O2 -c runtime/pir_rt_xtensa_sf.pir -o "$RT_SF_O" 2>>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile soft-float runtime for pic24:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi

select_crt() {
    src_file="$1"
    if grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32.*cc[[:space:]]+"c"' "$src_file"; then
        echo "$CRT_I32"
    elif grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32' "$src_file"; then
        echo "$CRT_SRET"
    else
        echo "$CRT_I16"
    fi
}

run_pic24_suite() {
    dir="$1"
    echo "[PIC24 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        set +e
        "$BIN" --interp --target="$TARGET" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        crt_o="$(select_crt "$f")"

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target="$TARGET" -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: PIC24 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: PIC24 asm codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # DWARF .file/.loc records require an external assembler.
            if grep -Eq '^\.file[[:space:]]+[0-9]+' "$f"; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: PIC24 obj codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # Skip live execution only on tests that hardcode 64-bit size_t shims,
            # host POSIX PAL, or 512-bit AVX512 SIMD emulation.
            if [ "$base" = "21_heap_libc_shims" ] || [ "$base" = "22_mem_and_str_shims" ] || \
               [ "$base" = "21_heap_malloc_realloc_free" ] || \
               [ "$base" = "16_pal_os_abi" ] || [ "$base" = "28_v1_m1_features" ] || \
               [ "$base" = "42_x64_avx512_fma_bmi2" ]; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$LD_BIN" --gc-sections -T runtime/pic24.ld "$crt_o" "$obj" "$RT_PIR_O" "$RT_SF_O" -o "$elf" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: PIC24 pirld link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            set +e
            "$PIC24_SIM" --run "$elf" >"$TMP_DIR/sim.out" 2>"$TMP_DIR/sim.err"
            s_rc=$?
            set -e
            if [ "$s_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/sim.out"; then
                echo "FAIL: PIC24 sim vs interp mismatch ($opt) on $f (ref=$ref_rc sim=$s_rc)"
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

run_pic24_suite "tests/pic24_exec"
run_pic24_suite "tests/interp_exec"
run_pic24_suite "tests/hir_exec"
run_pic24_suite "tests/hir_m4_exec"

# Backend stress tests (compile -S and -c across all)
echo "[PIC24 gate] Compiling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for opt in -O0 -O2; do
        if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$TMP_DIR/bs_${base}_${opt#-}.s" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: PIC24 stress asm codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ "$base" != "audit_c1_obj_layout_and_relocs" ] && \
           ! grep -Eq '(^\.file[[:space:]]+[0-9]+|^\.asm([[:space:]]|$))' "$f"; then
            if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$TMP_DIR/bs_${base}_${opt#-}.o" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: PIC24 stress obj codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# Triple aliases check
echo "[PIC24 gate] Checking triple aliases..."
for tr in pic24-unknown-elf pic24-none-elf pic24f-unknown-elf pic24h-unknown-elf pic24e-unknown-elf dspic33-unknown-elf pic24 pic24f dspic dspic33 pic30; do
    if "$BIN" --target="$tr" -O2 -c tests/pic24_exec/01_pic24_comprehensive.pir -o "$TMP_DIR/alias_${tr}.o" 2>"$TMP_DIR/cg.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: codegen failed for triple $tr:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
    fi
done

# Byte-identical determinism check (both -S and -c)
echo "[PIC24 gate] Checking byte-identical deterministic PIC24 assembly & ELF32 emission..."
"$BIN" --target="$TARGET" -O2 -S tests/pic24_exec/01_pic24_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target="$TARGET" -O2 -S tests/pic24_exec/01_pic24_comprehensive.pir -o "$TMP_DIR/det2.s"
"$BIN" --target="$TARGET" -O2 -c tests/pic24_exec/01_pic24_comprehensive.pir -o "$TMP_DIR/det1.o"
"$BIN" --target="$TARGET" -O2 -c tests/pic24_exec/01_pic24_comprehensive.pir -o "$TMP_DIR/det2.o"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s" && cmp -s "$TMP_DIR/det1.o" "$TMP_DIR/det2.o"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic PIC24 emission"
    FAIL=$((FAIL + 1))
fi

echo "[PIC24 gate] Done: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
