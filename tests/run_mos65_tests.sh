#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# MOS 6502 / WDC 65C02 / WDC 65816 Verification & Live Differential Gate:
#   1. Differential LIR interpreter oracle (-O0 vs -O2)
#   2. Strict-ISA assembly emission, two-pass assembling & GC linking
#   3. Live execution on exact MOS 6502 / WDC 65C02 / WDC 65816 CPU simulator
#   4. Direct ELF32 (-c) + pirld linking + live ELF32 execution for all 3 CPUs
#   5. Triple aliases & byte-identical determinism

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_mos65.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

SIM="$TMP_DIR/mos65_as_sim"
cc -std=c99 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    tests/mos65_exec/mos65_as_sim.c -o "$SIM"

PIRLD=""
if [ -x ./build/pirld ]; then
    PIRLD="./build/pirld"
elif [ -x ./build/pirld-san ]; then
    PIRLD="./build/pirld-san"
fi

SF_PIRC="$BIN"
if [ -x ./build/pirc ]; then
    SF_PIRC="./build/pirc"
fi

echo "[MOS65 gate] Toolchain: PIRC=$BIN PIRLD=${PIRLD:-none} SIM=mos65_as_sim"

# Strong override stubs for PIR-CC `func @main(...) -> i32` (hidden sret ptr in r0)
SRET_6502="$TMP_DIR/sret_6502.s"
cat > "$SRET_6502" <<'EOF'
	.text
	.globl __pir_mos65_call_main
	.type __pir_mos65_call_main, @function
__pir_mos65_call_main:
	SEC
	LDA $1E
	SBC #$04
	STA $1E
	STA $00
	LDA $1F
	SBC #$00
	STA $1F
	STA $01
	LDA #$00
	STA $02
	STA $03
	JSR main
	LDY #$00
	LDA ($1E),Y
	STA $00
	INY
	LDA ($1E),Y
	STA $01
	CLC
	LDA $1E
	ADC #$04
	STA $1E
	LDA $1F
	ADC #$00
	STA $1F
	RTS
	.size __pir_mos65_call_main, .-__pir_mos65_call_main
EOF

SRET_65816="$TMP_DIR/sret_65816.s"
cat > "$SRET_65816" <<'EOF'
	.text
	.globl __pir_mos65_call_main
	.type __pir_mos65_call_main, @function
__pir_mos65_call_main:
	SEC
	LDA $1E
	SBC #$0004
	STA $1E
	STA $00
	STZ $02
	JSR main
	LDA ($1E)
	STA $00
	CLC
	LDA $1E
	ADC #$0004
	STA $1E
	RTS
	.size __pir_mos65_call_main, .-__pir_mos65_call_main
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

run_variant() {
    arch="$1"
    cpu="${arch#mos}"
    target="${arch}-unknown-elf"
    rt_asm="runtime/pir_rt_mos6502.S"
    sret_stub="$SRET_6502"
    if [ "$arch" = "mos65816" ]; then
        rt_asm="runtime/pir_rt_mos65816.S"
        sret_stub="$SRET_65816"
    fi

    echo "[MOS65 gate] === Testing $target (--cpu=$cpu) ==="
    rt_pir_s="$TMP_DIR/rt_${arch}.s"
    rt_sf_s="$TMP_DIR/sf_${arch}.s"
    if ! "$SF_PIRC" --target="$target" -O2 -S runtime/pir_rt_mos65.pir -o "$rt_pir_s" 2>"$TMP_DIR/rt.err"; then
        echo "FAIL: failed to compile runtime/pir_rt_mos65.pir for $target:"
        cat "$TMP_DIR/rt.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$SF_PIRC" --target="$target" -O2 -S runtime/pir_rt_xtensa_sf.pir -o "$rt_sf_s" 2>>"$TMP_DIR/rt.err"; then
        echo "FAIL: failed to compile soft-float runtime for $target:"
        cat "$TMP_DIR/rt.err"
        FAIL=$((FAIL + 1))
        return
    fi

    for dir in tests/mos65_exec tests/interp_exec tests/hir_exec tests/hir_m4_exec; do
        for f in "$dir"/[0-9]*.pir; do
            [ -f "$f" ] || continue
            base="$(basename "$f" .pir)"

            set +e
            "$BIN" --interp --target="$target" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
            ref_rc=$?
            set -e

            sret_arg=""
            if is_sret_main "$f"; then
                sret_arg="$sret_stub"
            fi

            for opt in -O0 -O2; do
                if [ "$opt" = "-O2" ]; then
                    set +e
                    "$BIN" --interp --target="$target" -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                    o2_rc=$?
                    set -e
                    if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                        echo "FAIL: $arch interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi

                asm="$TMP_DIR/${arch}_${base}_${opt#-}.s"
                if ! "$BIN" --target="$target" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                    echo "FAIL: $arch codegen ($opt) failed on $f:"
                    cat "$TMP_DIR/cg.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi

                # 64-bit size_t libc shims, host POSIX PAL, and huge -O0 tests exceeding 64 KiB
                # are verified with --assemble-only at -O0 and live-executed at -O2.
                if [ "$base" = "21_heap_libc_shims" ] || [ "$base" = "22_mem_and_str_shims" ] || \
                   [ "$base" = "16_pal_os_abi" ] || [ "$base" = "42_x64_avx512_fma_bmi2" ] || \
                   { [ "$arch" != "mos65816" ] && [ "$base" = "30_v1_m5_math_bitops_sat_exec" ]; } || \
                   { [ "$opt" = "-O0" ] && { [ "$base" = "13_optional_ops_ovf_bitops" ] || \
                     [ "$base" = "07_i128_mul_and_shifts" ] || \
                     [ "$base" = "11_mul_wide_and_carry" ] || \
                     [ "$base" = "14_mul_wide_and_carry" ] || \
                     [ "$base" = "30_v1_m5_math_bitops_sat_exec" ] || \
                     [ "$base" = "17_v1_m3_multiret_and_attrs" ]; }; }; then
                    if ! "$SIM" --cpu="$cpu" --assemble-only "$asm" 2>"$TMP_DIR/as.err"; then
                        echo "FAIL: $arch assemble-only ($opt) failed on $f:"
                        cat "$TMP_DIR/as.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                    PASS=$((PASS + 1))
                    continue
                fi

                set +e
                if [ -n "$sret_arg" ]; then
                    "$SIM" --cpu="$cpu" --max-steps 80000000 "$rt_asm" "$sret_arg" "$rt_pir_s" "$rt_sf_s" "$asm" \
                        >"$TMP_DIR/sim.out" 2>"$TMP_DIR/sim.err"
                else
                    "$SIM" --cpu="$cpu" --max-steps 80000000 "$rt_asm" "$rt_pir_s" "$rt_sf_s" "$asm" \
                        >"$TMP_DIR/sim.out" 2>"$TMP_DIR/sim.err"
                fi
                s_rc=$?
                set -e

                if [ "$s_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/sim.out"; then
                    echo "FAIL: $arch sim vs interp mismatch ($opt) on $f (ref=$ref_rc sim=$s_rc)"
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
    done

    # Direct ELF32 (-c) + pirld linking + live ELF32 execution!
    if [ -n "$PIRLD" ]; then
        echo "[MOS65 gate] Direct ELF32 (-c) + pirld + live execution for $target..."
        rt_o="$TMP_DIR/rt_asm_${arch}.o"
        if ! "$SIM" --cpu="$cpu" --emit-obj "$rt_o" "$rt_asm" 2>"$TMP_DIR/obj.err"; then
            echo "FAIL: $arch emit-obj runtime failed:"
            cat "$TMP_DIR/obj.err"
            FAIL=$((FAIL + 1))
        else
            for ef in tests/mos65_exec/02_mos65_edge_cases.pir tests/interp_exec/19_quicksort_in_place.pir; do
                ebase="$(basename "$ef" .pir)"
                t_o="$TMP_DIR/${arch}_${ebase}.o"
                t_elf="$TMP_DIR/${arch}_${ebase}.elf"
                set +e
                "$BIN" --interp --target="$target" -O0 "$ef" >"$TMP_DIR/eref.out" 2>"$TMP_DIR/eref.err"
                eref_rc=$?
                set -e
                if ! "$BIN" --target="$target" -O2 -c "$ef" -o "$t_o" 2>"$TMP_DIR/obj.err"; then
                    echo "FAIL: $arch direct -c failed on $ef:"
                    cat "$TMP_DIR/obj.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                extra_o=""
                if is_sret_main "$ef"; then
                    sret_o="$TMP_DIR/sret_${arch}.o"
                    "$SIM" --cpu="$cpu" --emit-obj "$sret_o" "$sret_stub"
                    extra_o="$sret_o"
                fi
                if ! "$PIRLD" -e _start "$rt_o" $extra_o "$t_o" -o "$t_elf" 2>"$TMP_DIR/ld.err"; then
                    echo "FAIL: $arch pirld failed on $ef:"
                    cat "$TMP_DIR/ld.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                set +e
                "$SIM" --cpu="$cpu" --elf "$t_elf" >"$TMP_DIR/esim.out" 2>"$TMP_DIR/esim.err"
                es_rc=$?
                set -e
                if [ "$es_rc" -ne "$eref_rc" ] || ! cmp -s "$TMP_DIR/eref.out" "$TMP_DIR/esim.out"; then
                    echo "FAIL: $arch ELF32 live mismatch on $ef (ref=$eref_rc elf=$es_rc)"
                    cat "$TMP_DIR/esim.err" 2>/dev/null || true
                    FAIL=$((FAIL + 1))
                else
                    PASS=$((PASS + 1))
                fi
            done
        fi
    fi

    # Real third-party simulator cross-check (SDCC ucsim_mos6502 for 6502 & 65C02S)
    if [ "$arch" != "mos65816" ] && command -v ucsim_mos6502 >/dev/null 2>&1; then
        uc_cpu="6502"
        [ "$arch" = "mos65c02" ] && uc_cpu="65C02S"
        echo "[MOS65 gate] Third-party ucsim_mos6502 (-t $uc_cpu) cross-check..."
        for uf in tests/mos65_exec/01_mos65_comprehensive.pir tests/mos65_exec/02_mos65_edge_cases.pir; do
            ubase="$(basename "$uf" .pir)"
            set +e
            "$BIN" --interp --target="$target" -O0 "$uf" >/dev/null 2>&1
            uref_rc=$?
            set -e
            u_ihx="$TMP_DIR/${arch}_${ubase}.ihx"
            "$SIM" --cpu="$cpu" --emit-ihx "$u_ihx" "$rt_asm" "$rt_pir_s" "$rt_sf_s" "$TMP_DIR/${arch}_${ubase}_O2.s"
            uc_rc="$(printf 'break rom w 0xfff1\nrun\nexpr /d rom[0xfff1]\nquit\n' | ucsim_mos6502 -q -t "$uc_cpu" "$u_ihx" 2>&1 | grep -E '^[0-9]+$' | tail -n 1)"
            if [ "${uc_rc:-}" = "$uref_rc" ]; then
                PASS=$((PASS + 1))
            else
                echo "FAIL: $arch ucsim_mos6502 ($uc_cpu) mismatch on $uf (ref=$uref_rc ucsim=${uc_rc:-none})"
                FAIL=$((FAIL + 1))
            fi
        done
    fi

    # Determinism check
    "$BIN" --target="$target" -O2 -S tests/mos65_exec/01_mos65_comprehensive.pir -o "$TMP_DIR/det1_${arch}.s"
    "$BIN" --target="$target" -O2 -S tests/mos65_exec/01_mos65_comprehensive.pir -o "$TMP_DIR/det2_${arch}.s"
    if cmp -s "$TMP_DIR/det1_${arch}.s" "$TMP_DIR/det2_${arch}.s"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: non-deterministic assembly for $target"
        FAIL=$((FAIL + 1))
    fi
}

run_variant "mos6502"
run_variant "mos65c02"
run_variant "mos65816"

# Backend stress suite across all 3 variants
echo "[MOS65 gate] Compiling & assembling tests/backend_stress/*.pir across 6502/65C02/65816..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for arch in mos6502 mos65c02 mos65816; do
        cpu="${arch#mos}"
        asm="$TMP_DIR/bs_${arch}_${base}.s"
        if ! "$BIN" --target="${arch}-unknown-elf" -O2 -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: $arch stress codegen failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$SIM" --cpu="$cpu" --assemble-only "$asm" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: $arch stress assemble failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        PASS=$((PASS + 1))
    done
done

# Triple aliases check
echo "[MOS65 gate] Checking triple aliases..."
for tr in mos6502-unknown-elf 6502-unknown-elf mos6502 6502 mos \
          mos65c02-unknown-elf 65c02-unknown-elf mos65c02 65c02 w65c02 \
          mos65816-unknown-elf 65816-unknown-elf mos65816 65816 w65816 65c816; do
    if "$BIN" --target="$tr" -O2 -S tests/mos65_exec/02_mos65_edge_cases.pir -o "$TMP_DIR/alias_${tr}.s" 2>"$TMP_DIR/cg.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: codegen failed for triple $tr:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
    fi
done

echo "[MOS65 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
