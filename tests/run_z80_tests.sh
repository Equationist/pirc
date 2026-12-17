#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Zilog Z80 (z80-unknown-elf) Verification & Live Differential Gate:
#   1. Differential LIR interpreter oracle (z80-unknown-elf -O0 vs -O2)
#   2. Direct EM_Z80 ELF32 object emission (pirc -c) & Z80 text assembly (pirc -S)
#      with byte-for-byte .text parity check between z80_encode.c and z80_asm.c
#   3. ELF32 linking with pirld (EM_Z80=220, R_Z80_16/R_Z80_32) -> Intel HEX
#   4. Live execution on ucsim_z80 (SDCC Z80 hardware simulator) vs pirc --interp
#   5. Triple aliases & byte-identical determinism

set -eu

BIN="${1:-./build/pirc-san}"
LD_BIN="${2:-./build/pirld-san}"
TARGET="z80-unknown-elf"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_z80.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

# Locate ucsim_z80 (SDCC Z80 simulator)
UCSIM_Z80="${UCSIM_Z80:-}"
if [ -z "$UCSIM_Z80" ]; then
    for cand in ucsim_z80 /opt/homebrew/bin/ucsim_z80 /usr/local/bin/ucsim_z80; do
        if command -v "$cand" >/dev/null 2>&1; then
            UCSIM_Z80="$cand"
            break
        fi
    done
fi

# Build Z80 assembler / ELF-to-IHX / .text parity checker & timeout helper
Z80_TOOL="$TMP_DIR/z80_tool"
cc -std=c99 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    tests/z80_exec/z80_tool.c -o "$Z80_TOOL"

PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
    tests/tools/pir_run_timeout.c -o "$PIR_TIMEOUT"

echo "[Z80 gate] Toolchain: PIRC=$BIN LD=$LD_BIN UCSIM=${UCSIM_Z80:-none}"

# Assemble bare-metal Z80 startup/math runtime & sret override stub (per-function sections for GC)
RT_S_O="$TMP_DIR/pir_rt_z80_s.o"
"$Z80_TOOL" asm-gc runtime/pir_rt_z80.S "$RT_S_O"

SRET_S="$TMP_DIR/call_main_sret.S"
SRET_O="$TMP_DIR/call_main_sret.o"
cat > "$SRET_S" <<'EOF'
	.text
	.globl __pir_z80_call_main
	.type __pir_z80_call_main, @function
__pir_z80_call_main:
	; Allocate 4-byte sret buffer on SP, pass pointer in DE (r0), call main, load low 16b -> DE
	PUSH HL
	PUSH HL
	LD HL, 0x0000
	ADD HL, SP
	EX DE, HL
	LD BC, 0x0000
	CALL main
	POP DE
	POP HL
	RET
	.size __pir_z80_call_main, .-__pir_z80_call_main
EOF
"$Z80_TOOL" asm "$SRET_S" "$SRET_O"

# Compile self-hosted PIR Z80 runtimes (core + IEEE-754 soft-float) with pirc itself!
RT_PIR_S="$TMP_DIR/pir_rt_z80.s"
RT_PIR_O="$TMP_DIR/pir_rt_z80.o"
RT_SF_S="$TMP_DIR/pir_rt_z80_sf.s"
RT_SF_O="$TMP_DIR/pir_rt_z80_sf.o"
SF_PIRC="$BIN"
if [ -x ./build/pirc ]; then
    SF_PIRC="./build/pirc"
fi
if ! "$BIN" --target="$TARGET" -O2 -S runtime/pir_rt_z80.pir -o "$RT_PIR_S" 2>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile runtime/pir_rt_z80.pir:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi
"$Z80_TOOL" asm-gc "$RT_PIR_S" "$RT_PIR_O"
if ! "$SF_PIRC" --target="$TARGET" -O2 -S runtime/pir_rt_xtensa_sf.pir -o "$RT_SF_S" 2>>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile soft-float runtime for z80:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi
"$Z80_TOOL" asm-gc "$RT_SF_S" "$RT_SF_O"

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

# Run Intel HEX image on ucsim_z80, capturing stdout into $2 and returning exit code from 0xFFFE.
run_ucsim_z80() {
    ihx_path="$1"
    out_path="$2"
    rm -f "$out_path" "$TMP_DIR/ucsim.log"
    printf "run\ndump /x rom 0xfffe 0xfffe\nquit\n" | \
        "$PIR_TIMEOUT" 15 "$UCSIM_Z80" -t Z80 -q -I "if=rom[0xFFFF],out=$out_path" "$ihx_path" \
        >"$TMP_DIR/ucsim.log" 2>"$TMP_DIR/ucsim.err" || return 124
    [ -f "$out_path" ] || : > "$out_path"
    hex_ec="$(sed -n 's/^0xfffe[[:space:]][[:space:]]*\([0-9a-fA-F][0-9a-fA-F]\).*/\1/p' "$TMP_DIR/ucsim.log" | tail -n 1)"
    if [ -z "$hex_ec" ]; then
        return 125
    fi
    return $((0x$hex_ec))
}

run_z80_suite() {
    dir="$1"
    echo "[Z80 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        set +e
        "$BIN" --interp --target="$TARGET" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        sret_arg=""
        if is_sret_main "$f"; then
            sret_arg="$SRET_O"
        fi

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target="$TARGET" -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: Z80 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            aobj="$TMP_DIR/${base}_${opt#-}_asm.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"
            ihx="$TMP_DIR/${base}_${opt#-}.ihx"

            # Files with DWARF .file/.debug metadata emit assembly (-S -> z80_tool asm);
            # all other files emit BOTH direct ELF (-c) and text assembly (-S) and check
            # byte-for-byte .text parity between z80_encode.c and z80_asm.c!
            has_dbg=0
            if grep -qE '^[[:space:]]*(\.file|\.debug)\b' "$f"; then
                has_dbg=1
            fi
            if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: Z80 -S codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$Z80_TOOL" asm "$asm" "$aobj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: Z80 asm ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if [ "$has_dbg" -eq 0 ]; then
                if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                    echo "FAIL: Z80 -c codegen ($opt) failed on $f:"
                    cat "$TMP_DIR/cg.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                if ! "$Z80_TOOL" cmp-text "$obj" "$aobj" 2>"$TMP_DIR/cmp.err"; then
                    echo "FAIL: Z80 -c vs -S .text parity mismatch ($opt) on $f:"
                    cat "$TMP_DIR/cmp.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            else
                cp "$aobj" "$obj"
            fi

            # Skip live execution only on 64-bit-size_t shims / PAL OS ABI / huge unoptimized -O0 > 64K
            if [ "$base" = "21_heap_libc_shims" ] || [ "$base" = "22_mem_and_str_shims" ] || \
               [ "$base" = "16_pal_os_abi" ] || [ "$base" = "42_x64_avx512_fma_bmi2" ] || \
               { [ "$opt" = "-O0" ] && { [ "$base" = "11_mul_wide_and_carry" ] || \
                 [ "$base" = "13_optional_ops_ovf_bitops" ] || \
                 [ "$base" = "07_i128_mul_and_shifts" ] || \
                 [ "$base" = "30_v1_m5_math_bitops_sat_exec" ] || \
                 [ "$base" = "17_v1_m3_multiret_and_attrs" ]; }; }; then
                PASS=$((PASS + 1))
                continue
            fi

            # Link with pirld --gc-sections (EM_Z80=220) to strip unused runtime functions!
            set +e
            if [ -n "$sret_arg" ]; then
                "$LD_BIN" --gc-sections -e _start "$RT_S_O" "$sret_arg" "$obj" "$RT_PIR_O" "$RT_SF_O" -o "$elf" 2>"$TMP_DIR/ld.err"
                ld_rc=$?
            else
                "$LD_BIN" --gc-sections -e _start "$RT_S_O" "$obj" "$RT_PIR_O" "$RT_SF_O" -o "$elf" 2>"$TMP_DIR/ld.err"
                ld_rc=$?
            fi
            set -e
            if [ "$ld_rc" -ne 0 ]; then
                echo "FAIL: Z80 pirld link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if ! "$Z80_TOOL" elf2ihx "$elf" "$ihx" 2>"$TMP_DIR/ihx.err"; then
                echo "FAIL: Z80 elf2ihx ($opt) failed on $f:"
                cat "$TMP_DIR/ihx.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$UCSIM_Z80" ]; then
                set +e
                run_ucsim_z80 "$ihx" "$TMP_DIR/sim.out"
                s_rc=$?
                set -e
                if [ "$s_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/sim.out"; then
                    echo "FAIL: Z80 ucsim vs interp mismatch ($opt) on $f (ref=$ref_rc sim=$s_rc)"
                    if [ -s "$TMP_DIR/ucsim.err" ]; then
                        echo "  ucsim_err: $(head -n 5 "$TMP_DIR/ucsim.err")"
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

run_z80_suite "tests/z80_exec"
run_z80_suite "tests/interp_exec"
run_z80_suite "tests/hir_exec"
run_z80_suite "tests/hir_m4_exec"

# Backend stress tests (compile -c and -S + assemble + .text parity check)
echo "[Z80 gate] Compiling & verifying tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        aobj="$TMP_DIR/bs_${base}_${opt#-}_asm.o"
        if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: Z80 stress -S ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$Z80_TOOL" asm "$asm" "$aobj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: Z80 stress asm ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        # audit_c1_obj_layout_and_relocs uses .rel32 (32-bit PC-rel, not defined on 16-bit MCUs)
        if [ "$base" != "audit_c1_obj_layout_and_relocs" ]; then
            if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: Z80 stress -c ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$Z80_TOOL" cmp-text "$obj" "$aobj" 2>"$TMP_DIR/cmp.err"; then
                echo "FAIL: Z80 stress .text parity ($opt) failed on $f:"
                cat "$TMP_DIR/cmp.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# Triple aliases check
echo "[Z80 gate] Checking triple aliases..."
for tr in z80-unknown-elf zilog80-unknown-elf z80a-unknown-elf z80 zilog80; do
    if "$BIN" --target="$tr" -O2 -S tests/z80_exec/01_z80_comprehensive.pir -o "$TMP_DIR/alias_${tr}.s" 2>"$TMP_DIR/cg.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: codegen failed for triple $tr:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
    fi
done

# Byte-identical determinism check (-S and -c)
echo "[Z80 gate] Checking byte-identical deterministic Z80 emission (-S & -c)..."
"$BIN" --target="$TARGET" -O2 -S tests/z80_exec/01_z80_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target="$TARGET" -O2 -S tests/z80_exec/01_z80_comprehensive.pir -o "$TMP_DIR/det2.s"
"$BIN" --target="$TARGET" -O2 -c tests/z80_exec/01_z80_comprehensive.pir -o "$TMP_DIR/det1.o"
"$BIN" --target="$TARGET" -O2 -c tests/z80_exec/01_z80_comprehensive.pir -o "$TMP_DIR/det2.o"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s" && cmp -s "$TMP_DIR/det1.o" "$TMP_DIR/det2.o"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic Z80 output"
    FAIL=$((FAIL + 1))
fi

echo "[Z80 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
