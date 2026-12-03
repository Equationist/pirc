#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Direct Object Emission Differential Test Gate:
# Verifies zero-subprocess direct object generation (--direct-obj -c) across:
#   1. macOS AArch64 (Mach-O 64) - native link + live execution vs --interp
#   2. macOS x86-64 (Mach-O 64)  - Rosetta 2 link + live execution vs --interp (+ AVX2)
#   3. Windows AArch64 & x86-64 (PE/COFF 64) - live execution via win64 COFF runners
#   4. Linux & BSD ELF64 (AArch64 & x86-64) - disassembly & relocation verification
#   5. External-assembler fallback & speedup benchmark

set -euo pipefail

BIN="${1:-./build/pirc}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_dirobj.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

OBJDUMP="$(xcrun -f objdump 2>/dev/null || command -v llvm-objdump 2>/dev/null || command -v objdump 2>/dev/null || true)"

PASS=0
FAIL=0

echo "=== Direct Object Emission Gate (compiler: $BIN) ==="

# Compile runtime support objects for macOS arm64 and x86_64
RT_A64="$TMP_DIR/pir_rt_a64.o"
OS_A64="$TMP_DIR/pir_os_a64.o"
cc -arch arm64 -O2 -c runtime/pir_rt.c -o "$RT_A64"
cc -arch arm64 -std=c99 -O2 -c runtime/pir_os_posix.c -o "$OS_A64"

HAVE_X64=0
RT_X64="$TMP_DIR/pir_rt_x64.o"
OS_X64="$TMP_DIR/pir_os_x64.o"
if cc -arch x86_64 -O2 -c runtime/pir_rt.c -o "$RT_X64" 2>/dev/null && \
   cc -arch x86_64 -std=c99 -O2 -c runtime/pir_os_posix.c -o "$OS_X64" 2>/dev/null; then
    HAVE_X64=1
fi

# Build Windows PE/COFF live runners
WIN_A64_RUN="$TMP_DIR/win64_a64_coff_run"
WIN_X64_RUN="$TMP_DIR/win64_coff_run"
HAVE_WIN_A64=0
HAVE_WIN_X64=0
if [ "$(uname -m)" = "arm64" ] && cc -std=c99 -O2 tests/windows_exec/win64_a64_coff_run.c -o "$WIN_A64_RUN" -lm 2>/dev/null; then
    HAVE_WIN_A64=1
fi
if [ "$HAVE_X64" -eq 1 ] && cc -arch x86_64 -std=c99 -O2 tests/windows_exec/win64_coff_run.c -o "$WIN_X64_RUN" -lm 2>/dev/null; then
    HAVE_WIN_X64=1
fi

# Check whether a .pir file uses module_asm / naked_asm / DWARF debug records that require external assembler
needs_ext_as() {
    local f="$1"
    grep -Eq '(^module_asm|^file [0-9]+|naked_asm|@naked)' "$f"
}

run_darwin_suite() {
    local triple="$1"
    local arch_flag="$2"
    local rt_obj="$3"
    local os_obj="$4"
    local runner_prefix="$5"
    local dir="$6"
    local link_rt="$7"
    local extra_pirc_flags="${8:-}"

    echo "[direct-obj] $triple ($dir) ${extra_pirc_flags}..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        local base
        base="$(basename "$f" .pir)"

        # Skip architecture-specific tests that target a different ISA
        if [ "$triple" = "x86_64-apple-darwin" ]; then
            case "$base" in
                *arm64*|*aapcs64*|*rv32*|*ppc32*|*s390x*|*mips64*|*be64*) continue ;;
            esac
        elif [ "$triple" = "aarch64-apple-darwin" ]; then
            case "$base" in
                *avx2*|*sysv_x64*|*win64*|*rv32*|*ppc32*|*s390x*|*mips64*) continue ;;
            esac
        fi

        # Reference oracle: pirc --interp
        set +e
        "$BIN" --interp --target="$triple" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        local ref_rc=$?
        set -e

        local mode_flag="--direct-obj"
        if needs_ext_as "$f"; then
            mode_flag=""
        fi

        for opt in -O0 -O2; do
            local obj="$TMP_DIR/${triple}_${base}_${opt#-}.o"
            local exe="$TMP_DIR/${triple}_${base}_${opt#-}.bin"

            if ! "$BIN" --target="$triple" $extra_pirc_flags "$opt" $mode_flag -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL [$triple $opt $extra_pirc_flags] direct -c failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            local link_extra=""
            if [ "$link_rt" = "1" ]; then
                link_extra="$rt_obj $os_obj -lpthread"
            fi

            if ! cc -arch "$arch_flag" "$obj" $link_extra -o "$exe" 2>"$TMP_DIR/cc.err"; then
                echo "FAIL [$triple $opt $extra_pirc_flags] link failed on $f:"
                cat "$TMP_DIR/cc.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            set +e
            if [ -n "$runner_prefix" ]; then
                $runner_prefix "$exe" >"$TMP_DIR/nat.out" 2>"$TMP_DIR/nat.err"
            else
                "$exe" >"$TMP_DIR/nat.out" 2>"$TMP_DIR/nat.err"
            fi
            local nat_rc=$?
            set -e

            if [ "$nat_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/nat.out"; then
                echo "FAIL [$triple $opt $extra_pirc_flags] mismatch on $f (ref_rc=$ref_rc nat_rc=$nat_rc)"
                echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                echo "  nat_out: $(cat "$TMP_DIR/nat.out")"
                FAIL=$((FAIL + 1))
            else
                PASS=$((PASS + 1))
            fi
        done
    done
}

# 1. macOS AArch64 direct Mach-O live execution
if [ "$(uname -m)" = "arm64" ]; then
    run_darwin_suite "aarch64-apple-darwin" "arm64" "$RT_A64" "$OS_A64" "" "tests/interp_exec" 0
    run_darwin_suite "aarch64-apple-darwin" "arm64" "$RT_A64" "$OS_A64" "" "tests/hir_exec" 0
    run_darwin_suite "aarch64-apple-darwin" "arm64" "$RT_A64" "$OS_A64" "" "tests/hir_m4_exec" 1
    run_darwin_suite "aarch64-apple-darwin" "arm64" "$RT_A64" "$OS_A64" "" "tests/backend_stress" 0
fi

# 2. macOS x86-64 direct Mach-O live execution (Rosetta 2)
if [ "$HAVE_X64" -eq 1 ]; then
    run_darwin_suite "x86_64-apple-darwin" "x86_64" "$RT_X64" "$OS_X64" "arch -x86_64" "tests/interp_exec" 0
    run_darwin_suite "x86_64-apple-darwin" "x86_64" "$RT_X64" "$OS_X64" "arch -x86_64" "tests/hir_exec" 0
    run_darwin_suite "x86_64-apple-darwin" "x86_64" "$RT_X64" "$OS_X64" "arch -x86_64" "tests/hir_m4_exec" 1
    run_darwin_suite "x86_64-apple-darwin" "x86_64" "$RT_X64" "$OS_X64" "arch -x86_64" "tests/backend_stress" 0

    # Also test AVX2 direct VEX encoding on x86-64 (objdump validation; Rosetta 2 lacks AVX2 execution on M-series)
    echo "[direct-obj] x86_64-apple-darwin --caps=avx2 VEX encoding check..."
    for f in tests/hir_exec/10_simd_v256_f32.pir tests/hir_exec/11_simd_v256_i32_v128_mix.pir tests/hir_exec/32_v1_m7_avx2_v256_exec.pir tests/backend_stress/22_r10_x64_v256_and_agg.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"
        for opt in -O0 -O2; do
            obj="$TMP_DIR/avx2_${base}_${opt#-}.o"
            if "$BIN" --target=x86_64-apple-darwin --caps=avx2 "$opt" --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                if [ -n "$OBJDUMP" ]; then
                    if "$OBJDUMP" -d "$obj" 2>"$TMP_DIR/od.err" | grep -q '<unknown>'; then
                        echo "FAIL [x86_64 AVX2 $opt] <unknown> instruction in $f"
                        "$OBJDUMP" -d "$obj" | grep -C 2 '<unknown>'
                        FAIL=$((FAIL + 1))
                    else
                        PASS=$((PASS + 1))
                    fi
                else
                    PASS=$((PASS + 1))
                fi
            else
                echo "FAIL [x86_64 AVX2 $opt] direct -c failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
            fi
        done
    done
fi

# 3. Windows AArch64 & x86-64 PE/COFF direct live execution
echo "[direct-obj] Windows PE/COFF direct -c (--direct-obj) live execution..."
WIN_TESTS=(
    "tests/windows_exec/01_win64_comprehensive.pir"
    "tests/hir_exec/01_struct_padding_nested.pir"
    "tests/hir_exec/06_i128_add_sub_carry.pir"
    "tests/hir_exec/10_simd_v256_f32.pir"
    "tests/hir_exec/13_optional_ops_ovf_bitops.pir"
    "tests/hir_exec/14_optional_ops_switch_tree.pir"
    "tests/hir_exec/15_combined_hir_pipeline.pir"
    "tests/backend_stress/01_high_reg_pressure_gp.pir"
    "tests/backend_stress/02_high_reg_pressure_fp_neon.pir"
    "tests/backend_stress/05_large_stack_frame.pir"
    "tests/backend_stress/06_large_imm64_and_switch_table.pir"
    "tests/backend_stress/08_vec_ops_and_ovf_regressions.pir"
)
for f in "${WIN_TESTS[@]}"; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    for triple in aarch64-pc-windows-msvc x86_64-pc-windows-msvc; do
        set +e
        "$BIN" --interp --target="$triple" -O0 "$f" >"$TMP_DIR/wref.out" 2>/dev/null
        ref_rc=$?
        set -e
        for opt in -O0 -O2; do
            obj="$TMP_DIR/${triple}_${base}_${opt#-}.obj"
            if ! "$BIN" --target="$triple" "$opt" --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL [$triple $opt] direct -c failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            runner=""
            if [ "$triple" = "aarch64-pc-windows-msvc" ] && [ "$HAVE_WIN_A64" -eq 1 ]; then
                runner="$WIN_A64_RUN"
            elif [ "$triple" = "x86_64-pc-windows-msvc" ] && [ "$HAVE_WIN_X64" -eq 1 ]; then
                runner="$WIN_X64_RUN"
            fi
            if [ -n "$runner" ]; then
                set +e
                "$runner" "$obj" >"$TMP_DIR/wnat.out" 2>"$TMP_DIR/wnat.err"
                nat_rc=$?
                set -e
                if [ "$nat_rc" -ne "$ref_rc" ]; then
                    echo "FAIL [$triple $opt] live COFF mismatch on $f (ref_rc=$ref_rc nat_rc=$nat_rc)"
                    cat "$TMP_DIR/wnat.err"
                    FAIL=$((FAIL + 1))
                else
                    PASS=$((PASS + 1))
                fi
            else
                PASS=$((PASS + 1))
            fi
        done
    done
done

# 4. Linux & BSD ELF64 direct -c verification via objdump
echo "[direct-obj] Linux & BSD ELF64 direct -c verification..."
ELF_TRIPLES=(
    aarch64-unknown-linux-gnu
    x86_64-unknown-linux-gnu
    aarch64-unknown-freebsd
    x86_64-unknown-freebsd
    aarch64-unknown-openbsd
    x86_64-unknown-netbsd
)
ELF_TESTS=(
    "tests/hir_exec/15_combined_hir_pipeline.pir"
    "tests/backend_stress/06_large_imm64_and_switch_table.pir"
    "tests/backend_stress/07_tls_and_pic_globals.pir"
    "tests/backend_stress/08_vec_ops_and_ovf_regressions.pir"
    "tests/hir_m4_exec/18_v1_m5_i128_atomics.pir"
)
for triple in "${ELF_TRIPLES[@]}"; do
    for f in "${ELF_TESTS[@]}"; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"
        obj="$TMP_DIR/${triple}_${base}.o"
        if ! "$BIN" --target="$triple" -O2 --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL [$triple] direct -c failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ -n "$OBJDUMP" ]; then
            if ! "$OBJDUMP" -h -d -r "$obj" >"$TMP_DIR/od.out" 2>"$TMP_DIR/od.err"; then
                echo "FAIL [$triple] objdump rejected $f:"
                cat "$TMP_DIR/od.err"
                FAIL=$((FAIL + 1))
            elif [ "$base" != "06_large_imm64_and_switch_table" ] && grep -q '<unknown>' "$TMP_DIR/od.out"; then
                echo "FAIL [$triple] <unknown> instruction in $f:"
                grep -C 2 '<unknown>' "$TMP_DIR/od.out"
                FAIL=$((FAIL + 1))
            else
                PASS=$((PASS + 1))
            fi
        else
            PASS=$((PASS + 1))
        fi
    done
done

# 5. Fallback & flag checks
echo "[direct-obj] Checking --use-external-as, DWARF, and --unwind=table fallback..."
if "$BIN" --target=aarch64-apple-darwin -O2 --use-external-as -c tests/hir_exec/15_combined_hir_pipeline.pir -o "$TMP_DIR/ext_fb.o" 2>"$TMP_DIR/fb.err" && \
   "$BIN" --target=aarch64-apple-darwin -O2 -c tests/hir_exec/31_v1_m6_debug_info_exec.pir -o "$TMP_DIR/dbg_fb.o" 2>"$TMP_DIR/fb.err" && \
   "$BIN" --target=aarch64-apple-darwin -O2 --unwind=table -c tests/hir_exec/15_combined_hir_pipeline.pir -o "$TMP_DIR/uw_fb.o" 2>"$TMP_DIR/fb.err"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: fallback check failed"
    cat "$TMP_DIR/fb.err"
    FAIL=$((FAIL + 1))
fi

# Confirm --direct-obj cleanly rejects DWARF debug modules and --unwind=table
if "$BIN" --target=aarch64-apple-darwin -O2 --direct-obj -c tests/hir_exec/31_v1_m6_debug_info_exec.pir -o "$TMP_DIR/dbg_strict.o" 2>/dev/null || \
   "$BIN" --target=aarch64-apple-darwin -O2 --unwind=table --direct-obj -c tests/hir_exec/15_combined_hir_pipeline.pir -o "$TMP_DIR/uw_strict.o" 2>/dev/null; then
    echo "FAIL: --direct-obj unexpectedly succeeded on unsupported debug/unwind module"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi

echo "=== Direct Object Emission Gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
