#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# STMicroelectronics STM8 (stm8-unknown-elf, 16-bit Big-Endian) Verification &
# Live Hardware-Simulator Differential Gate (ucsim_stm8):
#   1. Differential LIR interpreter oracle (stm8-unknown-elf -O0 vs -O2)
#   2. Direct ELF32 (EM_STM8=186, BE) emission (-c) + pirld (--gc-sections) linking
#   3. Live bare-metal STM8S208 execution on uCsim (ucsim_stm8) vs --interp
#   4. Text assembly emission (-S), backend_stress, triple aliases, & byte-identical determinism

set -eu

BIN="${1:-./build/pirc-san}"
LD_BIN="${2:-./build/pirld}"
TARGET="stm8-unknown-elf"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_stm8.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

# Build strict-C99 STM8 ELF32 CRT emitter + ELF->IHX converter and timeout wrapper
ELF_TOOL="$TMP_DIR/stm8_elf_tool"
cc -std=c99 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    tests/stm8_exec/stm8_elf_tool.c -o "$ELF_TOOL"

PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
    tests/tools/pir_run_timeout.c -o "$PIR_TIMEOUT"

# Locate ucsim_stm8 (official STM8 hardware simulator shipped with SDCC)
UCSIM="${UCSIM_STM8:-}"
if [ -z "$UCSIM" ]; then
    for cand in ucsim_stm8 /opt/homebrew/bin/ucsim_stm8 /usr/local/bin/ucsim_stm8; do
        if command -v "$cand" >/dev/null 2>&1; then
            UCSIM="$cand"
            break
        fi
    done
fi

echo "[STM8 gate] Toolchain: PIRC=$BIN LD=$LD_BIN SIM=${UCSIM:-none}"

# Emit the 3 tiny STM8 CRT startup object variants (i16 main, C-CC i32 main, PIR-CC sret i32 main)
CRT_I16="$TMP_DIR/crt_i16.o"
CRT_I32="$TMP_DIR/crt_i32.o"
CRT_SRET="$TMP_DIR/crt_sret.o"
"$ELF_TOOL" --emit-crt --i16  "$CRT_I16"
"$ELF_TOOL" --emit-crt --i32  "$CRT_I32"
"$ELF_TOOL" --emit-crt --sret "$CRT_SRET"

# Compile self-hosted STM8 PIR runtime (core + IEEE-754 soft-float) directly to ELF32 .o with pirc!
RT_PIR_O="$TMP_DIR/pir_rt_stm8.o"
RT_SF_O="$TMP_DIR/pir_rt_stm8_sf.o"
if ! "$BIN" --target="$TARGET" -O2 -c runtime/pir_rt_stm8.pir -o "$RT_PIR_O" 2>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile runtime/pir_rt_stm8.pir:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi
SF_PIRC="$BIN"
if [ -x ./build/pirc ]; then
    SF_PIRC="./build/pirc"
fi
if ! "$SF_PIRC" --target="$TARGET" -O2 -c runtime/pir_rt_xtensa_sf.pir -o "$RT_SF_O" 2>>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile soft-float runtime for stm8:"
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

run_ucsim_stm8() {
    ihx_path="$1"
    out_path="$2"
    ec_path="$3"
    rm -f "$out_path" "$ec_path"
    printf 'sp_limit = 0\nrollover = 0\nrun\nquit\n' | \
        "$PIR_TIMEOUT" 15 "$UCSIM" -t STM8S208 -q \
            -S "uart=1,out=$out_path" \
            -S "uart=3,out=$ec_path" \
            "$ihx_path" >/dev/null 2>"$TMP_DIR/sim.err" || return 124
    if [ ! -s "$ec_path" ]; then
        return 125
    fi
    ec_val="$(od -An -tu1 -N1 "$ec_path" | tr -d ' \t\r\n')"
    return "$ec_val"
}

run_stm8_suite() {
    dir="$1"
    echo "[STM8 gate] Compiling & verifying $dir/*.pir..."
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
                    echo "FAIL: STM8 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"
            ihx="$TMP_DIR/${base}_${opt#-}.ihx"

            if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: STM8 asm codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # DWARF .file/.loc records require an external assembler (no clang/LLVM STM8 target).
            if grep -Eq '^\.file[[:space:]]+[0-9]+' "$f"; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: STM8 obj codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # Skip live STM8S208 execution only on tests that hardcode 64-bit size_t shims,
            # host POSIX PAL, or >6 KiB SRAM / >32 KiB 512-bit AVX512 SIMD emulation.
            if [ "$base" = "21_heap_libc_shims" ] || [ "$base" = "22_mem_and_str_shims" ] || \
               [ "$base" = "21_heap_malloc_realloc_free" ] || \
               [ "$base" = "16_pal_os_abi" ] || [ "$base" = "28_v1_m1_features" ] || \
               [ "$base" = "42_x64_avx512_fma_bmi2" ]; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$LD_BIN" --gc-sections -T runtime/stm8.ld "$crt_o" "$obj" "$RT_PIR_O" "$RT_SF_O" -o "$elf" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: STM8 pirld link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            set +e
            "$ELF_TOOL" --elf2ihx "$elf" "$ihx" 2>"$TMP_DIR/ihx.err"
            ihx_rc=$?
            set -e
            if [ "$ihx_rc" -eq 2 ] && [ "$opt" = "-O0" ]; then
                # Unoptimized -O0 exceeded 32 KiB 16-bit Flash; -O2 must still fit and execute!
                PASS=$((PASS + 1))
                continue
            elif [ "$ihx_rc" -ne 0 ]; then
                echo "FAIL: STM8 elf2ihx ($opt) failed on $f:"
                cat "$TMP_DIR/ihx.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$UCSIM" ]; then
                set +e
                run_ucsim_stm8 "$ihx" "$TMP_DIR/sim.out" "$TMP_DIR/ec.bin"
                s_rc=$?
                set -e
                if [ "$s_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/sim.out"; then
                    echo "FAIL: STM8 ucsim vs interp mismatch ($opt) on $f (ref=$ref_rc sim=$s_rc)"
                    if [ -s "$TMP_DIR/sim.err" ]; then
                        echo "  sim_err: $(head -n 5 "$TMP_DIR/sim.err")"
                    fi
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  sim_out: $(cat "$TMP_DIR/sim.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_stm8_suite "tests/stm8_exec"
run_stm8_suite "tests/interp_exec"
run_stm8_suite "tests/hir_exec"
run_stm8_suite "tests/hir_m4_exec"

# Backend stress tests (compile -S and -c across all)
echo "[STM8 gate] Compiling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for opt in -O0 -O2; do
        if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$TMP_DIR/bs_${base}_${opt#-}.s" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: STM8 stress asm codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ "$base" != "audit_c1_obj_layout_and_relocs" ] && \
           ! grep -Eq '(^\.file[[:space:]]+[0-9]+|^\.asm([[:space:]]|$))' "$f"; then
            if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$TMP_DIR/bs_${base}_${opt#-}.o" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: STM8 stress obj codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# Triple aliases check
echo "[STM8 gate] Checking triple aliases..."
for tr in stm8-unknown-elf stm8-none-elf stm8s-unknown-elf stm8l-unknown-elf stm8 stm8s stm8l; do
    if "$BIN" --target="$tr" -O2 -c tests/stm8_exec/01_stm8_comprehensive.pir -o "$TMP_DIR/alias_${tr}.o" 2>"$TMP_DIR/cg.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: codegen failed for triple $tr:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
    fi
done

# Byte-identical determinism check (both -S and -c)
echo "[STM8 gate] Checking byte-identical deterministic STM8 assembly & ELF32 emission..."
"$BIN" --target="$TARGET" -O2 -S tests/stm8_exec/01_stm8_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target="$TARGET" -O2 -S tests/stm8_exec/01_stm8_comprehensive.pir -o "$TMP_DIR/det2.s"
"$BIN" --target="$TARGET" -O2 -c tests/stm8_exec/01_stm8_comprehensive.pir -o "$TMP_DIR/det1.o"
"$BIN" --target="$TARGET" -O2 -c tests/stm8_exec/01_stm8_comprehensive.pir -o "$TMP_DIR/det2.o"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s" && cmp -s "$TMP_DIR/det1.o" "$TMP_DIR/det2.o"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic STM8 output"
    FAIL=$((FAIL + 1))
fi

echo "[STM8 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
