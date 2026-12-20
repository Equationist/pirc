#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Bare-Metal Embedded MCU Test & Benchmark Suite for Non-C Frontends:
#   Frontends : Ada 83 (ada-pir vs GCC/GNAT 16), Fortran 77 (f77-pir vs Flang),
#               Modula-2 PIM4 (m2-pir), Algol 68RS (a68-pir)
#   Targets   : cortex-m4f (thumbv7em-none-eabihf,   cm4_cycle_sim)
#               cortex-m0  (thumbv6m-none-eabi,      cm0_cycle_sim)
#               rv32imafc  (riscv32imafc-unknown-elf, rv_cycle_sim)
#               rv32imac   (riscv32imac-unknown-elf,  rv_cycle_sim)
#
# For every (target, frontend):
#   1. Compiles source -> PIR, verifies HIR (--verify-hir),
#   2. Compiles PIR -> MCU object at both -O0 and -O3, links bare-metal ELF
#      with pirld --gc-sections,
#   3. Compiles and links the reference compiler (GCC/GNAT for Ada, Flang for F77)
#      at -O3 when available,
#   4. Executes all ELFs on the exact cycle-accurate MCU simulator,
#   5. Verifies exact checksum match against the golden checksum (-O0 == -O3 == ref)
#      and verifies -O3 cycles <= -O0 cycles, reporting cycle counts & % vs ref.
#
# Env knobs:
#   PIRC=...          Override pirc binary (default: ./build/pirc; works with ./build/pirc-san)
#   PIRLD=...         Override pirld binary (default: ./build/pirld)
#   TARGETS=all|...   Space-separated subset of: cortex-m4f cortex-m0 rv32imafc rv32imac
#   FRONTENDS=all|... Space-separated subset of: ada f77 m2 a68
#   OUT_TSV=path      Output TSV file (default: tests/bench_suite/results/embedded_frontends.tsv)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
PIRLD="${PIRLD:-$ROOT/build/pirld}"
TARGETS="${TARGETS:-all}"
FRONTENDS="${FRONTENDS:-all}"
KERNELS="${KERNELS:-all}"
OUT_TSV="${OUT_TSV:-$ROOT/tests/bench_suite/results/embedded_frontends.tsv}"
UP="$ROOT/tests/bench_suite/.upstream"

"$ROOT/tests/bench_suite/fetch_upstream.sh" f77
"$ROOT/tests/bench_suite/fetch_upstream.sh" ada
"$ROOT/tests/bench_suite/fetch_upstream.sh" m2
"$ROOT/tests/bench_suite/fetch_upstream.sh" a68

ADA_PIR="$ROOT/frontends/ada-pir/ada-pir"
F77_PIR="$ROOT/frontends/f77-pir/f77-pir"
M2_PIR="$ROOT/frontends/m2-pir/bin/m2-pir"
A68_PIR="$ROOT/frontends/a68-pir/bin/a68-pir"

CLANG="$(pir_find_tool /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang || true)"
FLANG="$(pir_find_tool /opt/homebrew/bin/flang /usr/local/bin/flang flang || true)"
if [ -z "$CLANG" ]; then
    echo "ERROR: clang not found (needed to assemble/compile bare-metal runtime)" >&2
    exit 1
fi

# Auto-discover Alire/PATH GCC/GNAT, GM2, and GA68 cross toolchains for ARM & RISC-V
ARM_GNAT_ROOT=""
for d in "$HOME"/.local/share/alire/toolchains/gnat_arm_elf_*; do
    [ -x "$d/bin/arm-eabi-gcc" ] && ARM_GNAT_ROOT="$d"
done
RV_GNAT_ROOT=""
for d in "$HOME"/.local/share/alire/toolchains/gnat_riscv64_elf_*; do
    [ -x "$d/bin/riscv64-elf-gcc" ] && RV_GNAT_ROOT="$d"
done

ARM_GM2="$(pir_find_tool /opt/homebrew/bin/arm-none-eabi-gm2 "$HOME/.local/opt/arm-none-eabi-gcc16/bin/arm-none-eabi-gm2" arm-none-eabi-gm2 || true)"
RV_GM2="$(pir_find_tool /opt/homebrew/bin/riscv64-elf-gm2 "$HOME/.local/opt/riscv64-elf-gcc16/bin/riscv64-elf-gm2" riscv64-elf-gm2 || true)"
ARM_GA68="$(pir_find_tool /opt/homebrew/bin/arm-none-eabi-ga68 "$HOME/.local/opt/arm-none-eabi-gcc16/bin/arm-none-eabi-ga68" arm-none-eabi-ga68 || true)"
RV_GA68="$(pir_find_tool /opt/homebrew/bin/riscv64-elf-ga68 "$HOME/.local/opt/riscv64-elf-gcc16/bin/riscv64-elf-ga68" riscv64-elf-ga68 || true)"

for bin in "$PIRC" "$PIRLD" "$ADA_PIR" "$F77_PIR" "$M2_PIR" "$A68_PIR"; do
    if [ ! -x "$bin" ]; then
        echo "ERROR: required binary missing or not executable: $bin" >&2
        exit 1
    fi
done

TMPD="$(mktemp -d "${TMPDIR:-/tmp}/pirc_emb_fe.XXXXXX")"
trap 'rm -rf "$TMPD"' EXIT

want_item() {
    local list="$1" item="$2"
    [ "$list" = "all" ] && return 0
    case " $list " in *" $item "*) return 0 ;; *) return 1 ;; esac
}

# Map kernel ID -> frontend family (ada | f77 | m2 | a68)
kernel_fe() {
    case "$1" in
        ada_*) echo "ada" ;;
        f77_*) echo "f77" ;;
        m2_*)  echo "m2"  ;;
        a68_*) echo "a68" ;;
    esac
}

golden_chk() {
    case "$1" in
        ada_pid_ring)       echo "0x0257e062" ;;
        ada_can_crc)        echo "0x10602291" ;;
        ada_kalman_q12)     echo "0x3f01c78a" ;;
        ada_sort_search)    echo "0x000db988" ;;
        ada_nwg_mat)        echo "0x54a80f2d" ;;
        f77_dsp_fir)        echo "0x2fc31a28" ;;
        f77_biquad_fft)     echo "0x00aede0c" ;;
        f77_svpwm_lut)      echo "0x0f5c6e29" ;;
        f77_netlib_linpack) echo "0x5541aa27" ;;
        f77_netlib_fft)     echo "AUTO" ;;
        m2_rtos_cfg)        echo "0x5e57a932" ;;
        m2_proto_modbus)    echo "0x387c6f4e" ;;
        m2_flash_kv)        echo "0x40d64549" ;;
        m2_cocktail_sort)   echo "0x10e54cd3" ;;
        m2_ack_mathlib)     echo "0x576a3daf" ;;
        a68_ella_net)       echo "0x1ca2556e" ;;
        a68_dsp_lut)        echo "0x01704557" ;;
        a68_fsm_heap)       echo "0x2dc3902b" ;;
        a68_dra_lookup)     echo "0x459ebb10" ;;
        a68_dra_options)    echo "0x3a187aec" ;;
    esac
}

fe_label() {
    case "$1" in
        ada_pid_ring)       echo "ada83 (pid+ring)" ;;
        ada_can_crc)        echo "ada83 (can+crc)"  ;;
        ada_kalman_q12)     echo "ada83 (ekf+q12)"  ;;
        ada_sort_search)    echo "ada83 (sort+bin)" ;;
        ada_nwg_mat)        echo "ada83 (nwg+mat)"  ;;
        f77_dsp_fir)        echo "f77   (fir+mat4)" ;;
        f77_biquad_fft)     echo "f77   (iir+fft)"  ;;
        f77_svpwm_lut)      echo "f77   (svpwm)"    ;;
        f77_netlib_linpack) echo "f77   (linpack)"  ;;
        f77_netlib_fft)     echo "f77   (fftpack)"  ;;
        m2_rtos_cfg)        echo "m2    (rtos+cfg)" ;;
        m2_proto_modbus)    echo "m2    (cobs+mb)"  ;;
        m2_flash_kv)        echo "m2    (flash+kv)" ;;
        m2_cocktail_sort)   echo "m2    (cock+srt)" ;;
        m2_ack_mathlib)     echo "m2    (ack+math)" ;;
        a68_ella_net)       echo "a68   (ella+net)" ;;
        a68_dsp_lut)        echo "a68   (dsp+lut)"  ;;
        a68_fsm_heap)       echo "a68   (fsm+heap)" ;;
        a68_dra_lookup)     echo "a68   (dra+lkp)"  ;;
        a68_dra_options)    echo "a68   (dra+opt)"  ;;
    esac
}

ALL_KERNELS=(
    ada_pid_ring ada_can_crc ada_kalman_q12 ada_sort_search ada_nwg_mat
    f77_dsp_fir f77_biquad_fft f77_svpwm_lut f77_netlib_linpack f77_netlib_fft
    m2_rtos_cfg m2_proto_modbus m2_flash_kv m2_cocktail_sort m2_ack_mathlib
    a68_ella_net a68_dsp_lut a68_fsm_heap a68_dra_lookup a68_dra_options
)

# Build exact cycle-accurate MCU simulators & C99 stats reporter once
SIM_CM4="$TMPD/cm4_cycle_sim"
SIM_CM0="$TMPD/cm0_cycle_sim"
SIM_RV="$TMPD/rv_cycle_sim"
STATS_REPORT="$TMPD/stats_report"

cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/bench_suite/sim/cm4_cycle_sim.c" -o "$SIM_CM4" -lm
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/benchmarks_embedded/cm0_cycle_sim.c" -o "$SIM_CM0"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/benchmarks_embedded/rv_cycle_sim.c" -o "$SIM_RV"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/bench_suite/lib/stats_report.c" -o "$STATS_REPORT" -lm

mkdir -p "$(dirname "$OUT_TSV")"
printf "target\tfrontend\tbenchmark\tcompiler\tcycles\tinsns\tchecksum\tstatus\n" > "$OUT_TSV"

echo "=== Embedded MCU Frontend Suite (Ada 83 vs GNAT, F77 vs Flang, Modula-2 vs GM2, Algol 68 vs GA68) ==="
echo "  pirc     : $PIRC ($("$PIRC" --version))"
echo "  pirld    : $PIRLD"
echo "  clang    : $CLANG"
echo "  flang    : ${FLANG:-none}"
echo "  arm-gnat : ${ARM_GNAT_ROOT:+${ARM_GNAT_ROOT}/bin/arm-eabi-gcc}"
[ -z "$ARM_GNAT_ROOT" ] && echo "  arm-gnat : none"
echo "  rv-gnat  : ${RV_GNAT_ROOT:+${RV_GNAT_ROOT}/bin/riscv64-elf-gcc}"
[ -z "$RV_GNAT_ROOT" ] && echo "  rv-gnat  : none"
echo "  arm-gm2  : ${ARM_GM2:-none}"
echo "  rv-gm2   : ${RV_GM2:-none}"
echo "  arm-ga68 : ${ARM_GA68:-none}"
echo "  rv-ga68  : ${RV_GA68:-none}"
echo ""

# Emit PIR for one kernel targeting $tgt, appending the uniform @emb_fe_run adapter.
# Multi-module kernels populate EXTRA_PIRS=() with additional dependency PIR files.
emit_fe_pir() {
    local kern="$1" tgt="$2" wdir="$3" out_pir="$4" err_f="$5"
    local raw="$wdir/raw.pir"
    EXTRA_PIRS=()
    mkdir -p "$wdir"
    rm -f "$raw" "$out_pir"

    case "$kern" in
        ada_pid_ring|ada_can_crc|ada_kalman_q12|ada_sort_search|ada_nwg_mat)
            local src_adb="" ada_sym=""
            case "$kern" in
                ada_pid_ring)    src_adb="$SCRIPT_DIR/ada_pid_ring.adb";   ada_sym="@ada__ada_emb_kernel__ret_integer" ;;
                ada_can_crc)     src_adb="$SCRIPT_DIR/ada_can_crc.adb";    ada_sym="@ada__ada_can_crc__ret_integer" ;;
                ada_kalman_q12)  src_adb="$SCRIPT_DIR/ada_kalman_q12.adb"; ada_sym="@ada__ada_kalman_q12__ret_integer" ;;
                ada_sort_search)
                    src_adb="$wdir/ada_sort_search_all.ada"
                    ada_sym="@ada__ada_sort_search__ret_integer"
                    {
                        LC_ALL=C tr -d '\r' < "$UP/ada_sortarry/sortarry.ada"
                        echo ""
                        LC_ALL=C tr -d '\r' < "$UP/ada_search/search.ada"
                        echo ""
                        cat "$SCRIPT_DIR/ada_sort_search.adb"
                    } > "$src_adb"
                    ;;
                ada_nwg_mat)
                    src_adb="$wdir/ada_nwg_mat_all.ada"
                    ada_sym="@ada__ada_nwg_mat__ret_integer"
                    {
                        LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/ae.a"
                        echo ""
                        LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/grt.a"
                        echo ""
                        LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/grt_b.a"
                        echo ""
                        cat "$SCRIPT_DIR/ada_nwg_mat.adb"
                    } > "$src_adb"
                    ;;
            esac
            "$ADA_PIR" --pirc="$PIRC" --target="$tgt" --checks --emit-pir \
                -o "$raw" "$src_adb" >"$err_f" 2>&1 || return 1
            local ada_elabs=""
            local esym
            while IFS= read -r esym; do
                [ -n "$esym" ] && ada_elabs="${ada_elabs}    call ${esym}()
"
            done < <(grep -oE '@ada__[A-Za-z0-9_]+__elab_(spec|body)' "$raw" | awk '!seen[$0]++')
            cat "$raw" > "$out_pir"
            cat >> "$out_pir" <<EOF

.proc export @emb_fe_run () : i32, cc "c"
entry:
${ada_elabs}    %r = call ${ada_sym}()
    ret %r
.endproc
EOF
            ;;
        f77_dsp_fir|f77_biquad_fft|f77_svpwm_lut|f77_netlib_linpack|f77_netlib_fft)
            local src_f="" f77_sym=""
            case "$kern" in
                f77_dsp_fir)    src_f="$SCRIPT_DIR/f77_dsp_fir.f";    f77_sym="@f77emb_" ;;
                f77_biquad_fft) src_f="$SCRIPT_DIR/f77_biquad_fft.f"; f77_sym="@f77fft_" ;;
                f77_svpwm_lut)  src_f="$SCRIPT_DIR/f77_svpwm_lut.f";  f77_sym="@f77mot_" ;;
                f77_netlib_linpack)
                    src_f="$wdir/netlib_linpack.f"
                    f77_sym="@f77lin_"
                    cat "$UP/netlib_blas_s/saxpy.f" "$UP/netlib_blas_s/sdot.f" \
                        "$UP/netlib_blas_s/sscal.f" "$UP/netlib_blas_s/isamax.f" \
                        "$UP/netlib_linpack_s/sgefa.f" "$UP/netlib_linpack_s/sgesl.f" \
                        "$SCRIPT_DIR/f77_netlib_linpack.f" > "$src_f"
                    ;;
                f77_netlib_fft)
                    src_f="$wdir/netlib_fft.f"
                    f77_sym="@f77fpk_"
                    cat "$UP/netlib_fftpack/rffti.f"  "$UP/netlib_fftpack/rffti1.f" \
                        "$UP/netlib_fftpack/rfftf.f"  "$UP/netlib_fftpack/rfftf1.f" \
                        "$UP/netlib_fftpack/rfftb.f"  "$UP/netlib_fftpack/rfftb1.f" \
                        "$UP/netlib_fftpack/radf2.f"  "$UP/netlib_fftpack/radf3.f" \
                        "$UP/netlib_fftpack/radf4.f"  "$UP/netlib_fftpack/radf5.f" \
                        "$UP/netlib_fftpack/radfg.f" \
                        "$UP/netlib_fftpack/radb2.f"  "$UP/netlib_fftpack/radb3.f" \
                        "$UP/netlib_fftpack/radb4.f"  "$UP/netlib_fftpack/radb5.f" \
                        "$UP/netlib_fftpack/radbg.f" \
                        "$SCRIPT_DIR/f77_netlib_fft.f" > "$src_f"
                    ;;
            esac
            "$F77_PIR" --target="$tgt" \
                -o "$raw" "$src_f" >"$err_f" 2>&1 || return 1
            cat "$raw" > "$out_pir"
            cat >> "$out_pir" <<EOF

.proc export @emb_fe_run () : i32, cc "c"
entry:
    %r = call ${f77_sym}()
    ret %r
.endproc
EOF
            ;;
        m2_rtos_cfg|m2_proto_modbus|m2_flash_kv|m2_cocktail_sort|m2_ack_mathlib)
            local m2_mod="" dep_decls="" dep_init=""
            case "$kern" in
                m2_rtos_cfg)      m2_mod="EmbM2" ;;
                m2_proto_modbus)  m2_mod="EmbM2Proto" ;;
                m2_flash_kv)      m2_mod="EmbM2Flash" ;;
                m2_cocktail_sort)
                    m2_mod="EmbM2Sort"
                    cp "$UP/m2_cocktail/Sort.md" "$wdir/Sort.def"
                    cp "$UP/m2_cocktail/Sort.mi" "$wdir/Sort.mod"
                    "$M2_PIR" --target="$tgt" --out-dir "$wdir" "$wdir/Sort.def" >"$err_f" 2>&1 || return 1
                    "$M2_PIR" --target="$tgt" -I "$wdir" -o "$wdir/Sort.pir" "$wdir/Sort.mod" >>"$err_f" 2>&1 || return 1
                    EXTRA_PIRS+=("$wdir/Sort.pir")
                    dep_init="    call @M2__Sort__init()"
                    ;;
                m2_ack_mathlib)
                    m2_mod="EmbM2Math"
                    cat > "$wdir/EM.def" << 'M2EOF'
DEFINITION MODULE EM;
TYPE TrapHandler = PROCEDURE (INTEGER);
PROCEDURE FIF (arg1, arg2: LONGREAL; VAR intres: LONGREAL): LONGREAL;
PROCEDURE FEF (arg: LONGREAL; VAR exp: INTEGER): LONGREAL;
PROCEDURE TRP (n: INTEGER);
END EM.
M2EOF
                    cat > "$wdir/EM.mod" << 'M2EOF'
IMPLEMENTATION MODULE EM;
PROCEDURE FIF (arg1, arg2: LONGREAL; VAR intres: LONGREAL): LONGREAL;
VAR p, t: LONGREAL;
    neg: BOOLEAN;
    iv: LONGINT;
BEGIN
  p := arg1 * arg2;
  neg := p < 0.0;
  IF neg THEN t := -p ELSE t := p END;
  iv := VAL (LONGINT, TRUNC (t));
  intres := VAL (LONGREAL, iv);
  IF neg THEN intres := -intres END;
  RETURN p - intres;
END FIF;
PROCEDURE FEF (arg: LONGREAL; VAR exp: INTEGER): LONGREAL;
VAR neg: BOOLEAN;
    x: LONGREAL;
BEGIN
  exp := 0;
  IF arg = 0.0 THEN RETURN 0.0 END;
  neg := arg < 0.0;
  IF neg THEN x := -arg ELSE x := arg END;
  WHILE x >= 1.0 DO x := x * 0.5; INC (exp); END;
  WHILE x < 0.5 DO x := x * 2.0; DEC (exp); END;
  IF neg THEN x := -x END;
  RETURN x;
END FEF;
PROCEDURE TRP (n: INTEGER);
BEGIN HALT; END TRP;
END EM.
M2EOF
                    cat > "$wdir/Traps.def" << 'M2EOF'
DEFINITION MODULE Traps;
PROCEDURE Message (str: ARRAY OF CHAR);
PROCEDURE Trap (n: INTEGER);
END Traps.
M2EOF
                    cat > "$wdir/Traps.mod" << 'M2EOF'
IMPLEMENTATION MODULE Traps;
PROCEDURE Message (str: ARRAY OF CHAR); BEGIN END Message;
PROCEDURE Trap (n: INTEGER); BEGIN HALT; END Trap;
END Traps.
M2EOF
                    sed -E -e 's/([0-9])D([+-]?[0-9])/\1E\2/g' -e 's/([0-9])D([^A-Za-z0-9_]|$)/\1\2/g' \
                        "$UP/m2_ack/Mathlib.def" > "$wdir/Mathlib.def"
                    sed -E \
                        -e 's/([0-9])D([+-]?[0-9])/\1E\2/g' -e 's/([0-9])D([^A-Za-z0-9_]|$)/\1\2/g' \
                        -e 's/SHORT\(/VAL(REAL, /g' -e 's/LONG\(/VAL(LONGREAL, /g' \
                        -e 's/FLOATD\(/VAL(LONGREAL, /g' -e 's/TRUNCD\(/TRUNC(/g' \
                        "$UP/m2_ack/Mathlib.mod" > "$wdir/Mathlib.mod"
                    "$M2_PIR" --target="$tgt" --out-dir "$wdir" "$wdir/EM.def" >"$err_f" 2>&1 || return 1
                    "$M2_PIR" --target="$tgt" -I "$wdir" -o "$wdir/EM.pir" "$wdir/EM.mod" >>"$err_f" 2>&1 || return 1
                    "$M2_PIR" --target="$tgt" --out-dir "$wdir" "$wdir/Traps.def" >>"$err_f" 2>&1 || return 1
                    "$M2_PIR" --target="$tgt" -I "$wdir" -o "$wdir/Traps.pir" "$wdir/Traps.mod" >>"$err_f" 2>&1 || return 1
                    "$M2_PIR" --target="$tgt" -I "$wdir" --out-dir "$wdir" "$wdir/Mathlib.def" >>"$err_f" 2>&1 || return 1
                    "$M2_PIR" --target="$tgt" -I "$wdir" -o "$wdir/Mathlib.pir" "$wdir/Mathlib.mod" >>"$err_f" 2>&1 || return 1
                    EXTRA_PIRS+=("$wdir/EM.pir" "$wdir/Traps.pir" "$wdir/Mathlib.pir")
                    dep_decls='.proc extern @M2__EM__init () : void, cc "c", nounwind
.proc extern @M2__Traps__init () : void, cc "c", nounwind'
                    dep_init="    call @M2__EM__init()
    call @M2__Traps__init()
    call @M2__Mathlib__init()"
                    ;;
            esac
            "$M2_PIR" --target="$tgt" -I "$wdir" --out-dir "$wdir" \
                "$SCRIPT_DIR/${m2_mod}.def" >>"$err_f" 2>&1 || return 1
            "$M2_PIR" --target="$tgt" -I "$wdir" \
                -o "$raw" "$SCRIPT_DIR/${m2_mod}.mod" >>"$err_f" 2>&1 || return 1
            cat "$raw" > "$out_pir"
            cat >> "$out_pir" <<EOF

${dep_decls}
.proc export @emb_fe_run () : i32, cc "c"
entry:
${dep_init}
    call @M2__${m2_mod}__init()
    %r = call @M2__${m2_mod}__EmbRun()
    ret %r
.endproc
EOF
            ;;
        a68_ella_net|a68_dsp_lut|a68_fsm_heap|a68_dra_lookup|a68_dra_options)
            local a68_base="" dep_inits=""
            case "$kern" in
                a68_ella_net) a68_base="emba68" ;;
                a68_dsp_lut)  a68_base="emba68_dsp" ;;
                a68_fsm_heap) a68_base="emba68_fsm" ;;
                a68_dra_lookup)
                    a68_base="emba68_dra_lookup"
                    cat > "$wdir/environment.a68" << 'A68EOF'
DECS environment CONTEXT VOID:
  BOOL long long option := TRUE;
  SKIP
KEEP long long option
FINISH
A68EOF
                    sed '/^configinfo[[:space:]]*A68CONFIG[[:space:]]*"[^"]*";[[:space:]]*$/d' \
                        "$UP/a68_dra_src/lookup.a68" > "$wdir/lookup.a68"
                    "$A68_PIR" --target="$tgt" -I "$wdir" --out-dir "$wdir" -o "$wdir/environment.pir" "$wdir/environment.a68" >"$err_f" 2>&1 || return 1
                    "$A68_PIR" --target="$tgt" -I "$wdir" --out-dir "$wdir" -o "$wdir/lookup.pir" "$wdir/lookup.a68" >>"$err_f" 2>&1 || return 1
                    EXTRA_PIRS+=("$wdir/environment.pir" "$wdir/lookup.pir")
                    dep_inits="    call @__a68_init_environment()
    call @__a68_init_lookup()"
                    ;;
                a68_dra_options)
                    a68_base="emba68_dra_options"
                    sed '/^configinfo[[:space:]]*A68CONFIG[[:space:]]*"[^"]*";[[:space:]]*$/d' \
                        "$UP/a68_dra_prel/strops.a68" > "$wdir/strops.a68"
                    sed '/^configinfo[[:space:]]*A68CONFIG[[:space:]]*"[^"]*";[[:space:]]*$/d' \
                        "$UP/a68_dra_prel/options.a68" > "$wdir/options.a68"
                    "$A68_PIR" --target="$tgt" -I "$wdir" --out-dir "$wdir" -o "$wdir/strops.pir" "$wdir/strops.a68" >"$err_f" 2>&1 || return 1
                    "$A68_PIR" --target="$tgt" -I "$wdir" --out-dir "$wdir" -o "$wdir/options.pir" "$wdir/options.a68" >>"$err_f" 2>&1 || return 1
                    EXTRA_PIRS+=("$wdir/strops.pir" "$wdir/options.pir")
                    dep_inits="    call @__a68_init_strops()
    call @__a68_init_options()"
                    ;;
            esac
            "$A68_PIR" --target="$tgt" -I "$wdir" --out-dir "$wdir" \
                -o "$raw" "$SCRIPT_DIR/${a68_base}.a68" >>"$err_f" 2>&1 || return 1
            local a68_fn
            a68_fn="$(grep -oE "@__a68_${a68_base}_[A-Za-z0-9_]*embrun" "$raw" | head -n 1)"
            if [ -z "$a68_fn" ]; then
                echo "missing @__a68_${a68_base}_*embrun symbol" >"$err_f"
                return 1
            fi
            cat "$raw" > "$out_pir"
            if grep -qE "proc .*${a68_fn}.*: i32" "$raw"; then
                cat >> "$out_pir" <<EOF

.proc export @emb_fe_run () : i32, cc "c"
entry:
${dep_inits}
    call @__a68_init_${a68_base}()
    %np = const.ptr null
    %r = call ${a68_fn}(%np)
    ret %r
.endproc
EOF
            else
                cat >> "$out_pir" <<EOF

.proc export @emb_fe_run () : i32, cc "c"
entry:
${dep_inits}
    call @__a68_init_${a68_base}()
    %np = const.ptr null
    %r64 = call ${a68_fn}(%np)
    %r = trunc.i32 %r64
    ret %r
.endproc
EOF
            fi
            ;;
    esac
}

# Run one ELF in the simulator; outputs "<rc> <cycles> <insns> <chk>"
run_elf_sim() {
    local elf="$1"; shift
    local out_f="$TMPD/sim.out"
    local err_f="$TMPD/sim.err"
    set +e
    "$@" "$elf" >"$out_f" 2>"$err_f"
    local rc=$?
    set -e
    local cyc ins chk
    cyc="$(awk '{for(i=1;i<=NF;i++) if($i~/^CYCLES=/){sub(/^CYCLES=/,"",$i); print $i; exit}}' "$err_f")"
    ins="$(awk '{for(i=1;i<=NF;i++) if($i~/^INSNS=/){sub(/^INSNS=/,"",$i); print $i; exit}}' "$err_f")"
    chk="$(LC_ALL=C awk -F= '/^CHK=/{print $2; exit}' "$out_f" | tr -d '\r\n')"
    echo "${rc} ${cyc:-0} ${ins:-0} ${chk:-NONE}"
}

# Compile reference compiler object + tiny emb_fe_run bridge when available.
# Sets REF_NAME and REF_OBJS (space-separated) on success; leaves REF_NAME="" if unavailable.
build_ref_objs() {
    local tname="$1" kern="$2" wdir="$3" err_f="$4"
    local fe
    fe="$(kernel_fe "$kern")"
    REF_NAME=""
    REF_OBJS=()
    local rdir="$wdir/ref"
    mkdir -p "$rdir"

    local clang_tgt_flags=()
    case "$tname" in
        cortex-m4f) clang_tgt_flags=(--target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard) ;;
        cortex-m0)  clang_tgt_flags=(--target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft) ;;
        rv32imafc)  clang_tgt_flags=(--target=riscv32-unknown-elf -march=rv32imafc -mabi=ilp32f -mno-relax) ;;
        rv32imac)   clang_tgt_flags=(--target=riscv32-unknown-elf -march=rv32imac -mabi=ilp32 -mno-relax) ;;
    esac

    if [ "$fe" = "ada" ]; then
        local gnat_cc="" gnat_flags=()
        case "$tname" in
            cortex-m4f)
                [ -n "$ARM_GNAT_ROOT" ] || return 0
                gnat_cc="$ARM_GNAT_ROOT/bin/arm-eabi-gcc"
                gnat_flags=(-mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard
                            --RTS="$ARM_GNAT_ROOT/arm-eabi/lib/gnat/light-cortex-m4f")
                ;;
            cortex-m0)
                [ -n "$ARM_GNAT_ROOT" ] || return 0
                gnat_cc="$ARM_GNAT_ROOT/bin/arm-eabi-gcc"
                gnat_flags=(-mcpu=cortex-m0 -mthumb
                            --RTS="$ARM_GNAT_ROOT/arm-eabi/lib/gnat/light-cortex-m0")
                ;;
            rv32imafc)
                [ -n "$RV_GNAT_ROOT" ] || return 0
                gnat_cc="$RV_GNAT_ROOT/bin/riscv64-elf-gcc"
                gnat_flags=(-march=rv32imafc -mabi=ilp32f -mno-relax
                            --RTS="$RV_GNAT_ROOT/riscv64-elf/lib/gnat/light-rv32imafc")
                ;;
            rv32imac)
                [ -n "$RV_GNAT_ROOT" ] || return 0
                gnat_cc="$RV_GNAT_ROOT/bin/riscv64-elf-gcc"
                gnat_flags=(-march=rv32imac -mabi=ilp32 -mno-relax
                            --RTS="$RV_GNAT_ROOT/riscv64-elf/lib/gnat/light-rv32imac")
                ;;
        esac
        REF_NAME="gnat16"
        local src_adb="" unit_name="" gnat_extra_objs=()
        case "$kern" in
            ada_pid_ring)    src_adb="$SCRIPT_DIR/ada_pid_ring.adb";    unit_name="ada_emb_kernel" ;;
            ada_can_crc)     src_adb="$SCRIPT_DIR/ada_can_crc.adb";     unit_name="ada_can_crc" ;;
            ada_kalman_q12)  src_adb="$SCRIPT_DIR/ada_kalman_q12.adb";  unit_name="ada_kalman_q12" ;;
            ada_sort_search)
                src_adb="$SCRIPT_DIR/ada_sort_search.adb"
                unit_name="ada_sort_search"
                LC_ALL=C tr -d '\r' < "$UP/ada_sortarry/sortarry.ada" | awk '
                    /^package body Sort_Utilities/ { b=1 }
                    { if (!b) print > "'"$rdir"'/sort_utilities.ads"; else print > "'"$rdir"'/sort_utilities.adb" }
                '
                LC_ALL=C tr -d '\r' < "$UP/ada_search/search.ada" | awk '
                    /^package body Search_Utilities/ { b=1 }
                    { if (!b) print > "'"$rdir"'/search_utilities.ads"; else print > "'"$rdir"'/search_utilities.adb" }
                '
                (cd "$rdir" && "$gnat_cc" -c -gnat83 -O3 "${gnat_flags[@]}" sort_utilities.adb -o sort_utilities.o && \
                               "$gnat_cc" -c -gnat83 -O3 "${gnat_flags[@]}" search_utilities.adb -o search_utilities.o) >"$err_f" 2>&1 || return 1
                gnat_extra_objs=("$rdir/sort_utilities.o" "$rdir/search_utilities.o")
                ;;
            ada_nwg_mat)
                src_adb="$SCRIPT_DIR/ada_nwg_mat.adb"
                unit_name="ada_nwg_mat"
                LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/ae.a" | awk '
                    /^package body Array_Exceptions/ { b=1 }
                    { if (!b) print > "'"$rdir"'/array_exceptions.ads"; else print > "'"$rdir"'/array_exceptions.adb" }
                '
                LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/grt.a"   > "$rdir/generic_real_types.ads"
                LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/grt_b.a" > "$rdir/generic_real_types.adb"
                (cd "$rdir" && "$gnat_cc" -c -gnat83 -O3 "${gnat_flags[@]}" array_exceptions.adb -o array_exceptions.o && \
                               "$gnat_cc" -c -gnat83 -O3 "${gnat_flags[@]}" generic_real_types.adb -o generic_real_types.o) >"$err_f" 2>&1 || return 1
                gnat_extra_objs=("$rdir/array_exceptions.o" "$rdir/generic_real_types.o")
                ;;
        esac
        cp "$src_adb" "$rdir/${unit_name}.adb"
        cat > "$rdir/bridge.c" <<EOF
#include <stdint.h>
extern int _ada_${unit_name}(void);
uint32_t emb_fe_run(void) { return (uint32_t)_ada_${unit_name}(); }
EOF
        (cd "$rdir" && "$gnat_cc" -c -gnat83 -O3 "${gnat_flags[@]}" "${unit_name}.adb" -o "${unit_name}.o") >>"$err_f" 2>&1 || return 1
        "$CLANG" "${clang_tgt_flags[@]}" -ffreestanding -O2 -c "$rdir/bridge.c" -o "$rdir/bridge.o" >>"$err_f" 2>&1 || return 1
        REF_OBJS=(${gnat_extra_objs[@]+"${gnat_extra_objs[@]}"} "$rdir/${unit_name}.o" "$rdir/bridge.o")
        return 0
    fi

    if [ "$fe" = "f77" ] && [ -n "$FLANG" ]; then
        REF_NAME="flang"
        local src_f="" f77_fn=""
        case "$kern" in
            f77_dsp_fir)        src_f="$SCRIPT_DIR/f77_dsp_fir.f";    f77_fn="f77emb_" ;;
            f77_biquad_fft)     src_f="$SCRIPT_DIR/f77_biquad_fft.f"; f77_fn="f77fft_" ;;
            f77_svpwm_lut)      src_f="$SCRIPT_DIR/f77_svpwm_lut.f";  f77_fn="f77mot_" ;;
            f77_netlib_linpack) src_f="$wdir/netlib_linpack.f";       f77_fn="f77lin_" ;;
            f77_netlib_fft)     src_f="$wdir/netlib_fft.f";           f77_fn="f77fpk_" ;;
        esac
        # Flang 23 TargetRewrite handles 32-bit LE via i386-unknown-elf (falling back
        # to x86_64-unknown-linux-gnu for modernized BLAS loops); lower the resulting
        # target-neutral LLVM IR to the exact MCU target with Clang -O3.
        if ! "$FLANG" --target=i386-unknown-elf -O0 -emit-llvm -S "$src_f" \
                -o "$rdir/f77.ll" >"$err_f" 2>&1; then
            "$FLANG" --target=x86_64-unknown-linux-gnu -O0 -emit-llvm -S "$src_f" \
                -o "$rdir/f77.ll" >"$err_f" 2>&1 || return 1
        fi
        sed -e '/^target triple =/d' -e '/^target datalayout =/d' \
            -e 's/"target-cpu"="[^"]*"//g' -e 's/"target-features"="[^"]*"//g' \
            "$rdir/f77.ll" > "$rdir/f77_clean.ll"
        "$CLANG" -Wno-override-module "${clang_tgt_flags[@]}" -O3 -x ir \
            -c "$rdir/f77_clean.ll" -o "$rdir/f77.o" >>"$err_f" 2>&1 || return 1
        cat > "$rdir/bridge.c" <<EOF
#include <stdint.h>
extern int ${f77_fn}(void);
uint32_t emb_fe_run(void) { return (uint32_t)${f77_fn}(); }
EOF
        "$CLANG" "${clang_tgt_flags[@]}" -ffreestanding -O2 -c "$rdir/bridge.c" -o "$rdir/bridge.o" >>"$err_f" 2>&1 || return 1
        REF_OBJS=("$rdir/f77.o" "$rdir/bridge.o")
        return 0
    fi

    if [ "$fe" = "m2" ]; then
        local gm2_cc="" gm2_flags=()
        case "$tname" in
            cortex-m4f)
                [ -n "$ARM_GM2" ] || return 0
                gm2_cc="$ARM_GM2"
                if [ "$kern" = "m2_ack_mathlib" ]; then
                    gm2_flags=(-mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard)
                else
                    gm2_flags=(-mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard)
                fi
                ;;
            cortex-m0)
                [ -n "$ARM_GM2" ] || return 0
                gm2_cc="$ARM_GM2"
                gm2_flags=(-mcpu=cortex-m0 -mthumb -mfloat-abi=soft)
                ;;
            rv32imafc)
                [ "$kern" = "m2_ack_mathlib" ] && return 0
                [ -n "$RV_GM2" ] || return 0
                gm2_cc="$RV_GM2"
                gm2_flags=(-march=rv32imafc -mabi=ilp32f -mno-relax)
                ;;
            rv32imac)
                [ "$kern" = "m2_ack_mathlib" ] && return 0
                [ -n "$RV_GM2" ] || return 0
                gm2_cc="$RV_GM2"
                gm2_flags=(-march=rv32imac -mabi=ilp32 -mno-relax)
                ;;
        esac
        REF_NAME="gm216"
        local m2_mod="" m2_extra_objs=()
        case "$kern" in
            m2_rtos_cfg)      m2_mod="EmbM2" ;;
            m2_proto_modbus)  m2_mod="EmbM2Proto" ;;
            m2_flash_kv)      m2_mod="EmbM2Flash" ;;
            m2_cocktail_sort)
                m2_mod="EmbM2Sort"
                cp "$UP/m2_cocktail/Sort.md" "$rdir/Sort.def"
                cp "$UP/m2_cocktail/Sort.mi" "$rdir/Sort.mod"
                "$gm2_cc" -c -fpim4 -O3 -ffunction-sections -fdata-sections "${gm2_flags[@]}" \
                    -I"$rdir" "$rdir/Sort.mod" -o "$rdir/Sort.o" >"$err_f" 2>&1 || return 1
                m2_extra_objs=("$rdir/Sort.o")
                ;;
            m2_ack_mathlib)
                m2_mod="EmbM2Math"
                cp "$wdir/EM.def" "$wdir/EM.mod" "$wdir/Traps.def" "$wdir/Traps.mod" \
                   "$wdir/Mathlib.def" "$wdir/Mathlib.mod" "$rdir/"
                "$gm2_cc" -c -fpim4 -O3 -ffunction-sections -fdata-sections "${gm2_flags[@]}" \
                    -I"$rdir" "$rdir/EM.mod" -o "$rdir/EM.o" >"$err_f" 2>&1 || return 1
                "$gm2_cc" -c -fpim4 -O3 -ffunction-sections -fdata-sections "${gm2_flags[@]}" \
                    -I"$rdir" "$rdir/Traps.mod" -o "$rdir/Traps.o" >>"$err_f" 2>&1 || return 1
                "$gm2_cc" -c -fpim4 -O3 -ffunction-sections -fdata-sections "${gm2_flags[@]}" \
                    -I"$rdir" "$rdir/Mathlib.mod" -o "$rdir/Mathlib.o" >>"$err_f" 2>&1 || return 1
                m2_extra_objs=("$rdir/EM.o" "$rdir/Traps.o" "$rdir/Mathlib.o")
                ;;
        esac
        cp "$SCRIPT_DIR/${m2_mod}.def" "$rdir/${m2_mod}.def"
        # Translate m2-pir's Swiss LONGINT suffix (nnnD) and LONG()/INTEGER() casts to standard PIM4 for gm2
        sed -E -e 's/([0-9]+)D/\1/g' -e 's/LONG\(/VAL(LONGINT, /g' -e 's/INTEGER\(/VAL(INTEGER, /g' \
            "$SCRIPT_DIR/${m2_mod}.mod" > "$rdir/${m2_mod}.mod"
        "$gm2_cc" -c -fpim4 -O3 -ffunction-sections -fdata-sections "${gm2_flags[@]}" \
            -I"$rdir" "$rdir/${m2_mod}.mod" -o "$rdir/${m2_mod}.o" >>"$err_f" 2>&1 || return 1
        cat > "$rdir/bridge.c" <<EOF
#include <stdint.h>
extern long long ${m2_mod}_EmbRun(void);
uint32_t emb_fe_run(void) { return (uint32_t)${m2_mod}_EmbRun(); }
EOF
        "$CLANG" "${clang_tgt_flags[@]}" -ffreestanding -O2 -c "$rdir/bridge.c" -o "$rdir/bridge.o" >>"$err_f" 2>&1 || return 1
        REF_OBJS=(${m2_extra_objs[@]+"${m2_extra_objs[@]}"} "$rdir/${m2_mod}.o" "$rdir/bridge.o")
        return 0
    fi

    if [ "$fe" = "a68" ]; then
        case "$kern" in
            a68_dra_lookup|a68_dra_options)
                # DRA Algol 68RS multi-module DECS units use RS-specific FORALL/VECTOR/DECS syntax
                return 0
                ;;
        esac
        local ga68_cc="" ga68_flags=()
        case "$tname" in
            cortex-m4f)
                [ -n "$ARM_GA68" ] || return 0
                ga68_cc="$ARM_GA68"
                ga68_flags=(-mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard)
                ;;
            cortex-m0)
                [ -n "$ARM_GA68" ] || return 0
                ga68_cc="$ARM_GA68"
                ga68_flags=(-mcpu=cortex-m0 -mthumb -mfloat-abi=soft)
                ;;
            rv32imafc)
                [ -n "$RV_GA68" ] || return 0
                ga68_cc="$RV_GA68"
                ga68_flags=(-march=rv32imafc -mabi=ilp32f -mno-relax)
                ;;
            rv32imac)
                [ -n "$RV_GA68" ] || return 0
                ga68_cc="$RV_GA68"
                ga68_flags=(-march=rv32imac -mabi=ilp32 -mno-relax)
                ;;
        esac
        REF_NAME="ga6816"
        local a68_base=""
        case "$kern" in
            a68_ella_net) a68_base="emba68" ;;
            a68_dsp_lut)  a68_base="emba68_dsp" ;;
            a68_fsm_heap) a68_base="emba68_fsm" ;;
        esac
        {
            echo "MODULE EMBA ="
            echo "DEF"
            sed -E \
                -e 's/^DECS .*$//' \
                -e 's/^KEEP .*$//' \
                -e 's/^FINISH$//' \
                -e 's/VECTOR\[/[/g' \
                -e 's/VECTOR\[\]/[]/g' \
                -e 's/^  PROC emb run = INT:/  PUB PROC emb run = INT:/' \
                "$SCRIPT_DIR/${a68_base}.a68"
            echo "  ; SKIP"
            echo "FED"
        } > "$rdir/${a68_base}.a68"
        "$ga68_cc" -c -fstropping=upper -fbuilding-libga68 -O3 -ffunction-sections -fdata-sections \
            "${ga68_flags[@]}" "$rdir/${a68_base}.a68" -o "$rdir/${a68_base}.o" >"$err_f" 2>&1 || return 1
        cat > "$rdir/bridge.c" <<'EOF'
#include <stdint.h>
extern void EMBA__prelude(void);
extern int EMBA_embrun(void);
uint32_t emb_fe_run(void) {
    EMBA__prelude();
    return (uint32_t)EMBA_embrun();
}
EOF
        "$CLANG" "${clang_tgt_flags[@]}" -ffreestanding -O2 -c "$rdir/bridge.c" -o "$rdir/bridge.o" >>"$err_f" 2>&1 || return 1
        REF_OBJS=("$rdir/${a68_base}.o" "$rdir/bridge.o")
        return 0
    fi

    return 0
}

PASS=0
FAIL=0

run_target_suite() {
    local tname="$1"
    local ptgt="$2"
    local ld_flags="$3"
    local ld_script="$4"
    local rt_s_o="$5"
    local rt_c_o="$6"
    local harness_o="$7"
    shift 7
    local sim_cmd=("$@")

    echo "--- ${tname} (${ptgt}) ---"
    printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  %s\n" \
        "FRONTEND" "CHECKSUM" "O0 CYCLES" "O3 CYCLES" "REF CYCLES" "vs REF" "STATUS"

    for kern in "${ALL_KERNELS[@]}"; do
        local fe
        fe="$(kernel_fe "$kern")"
        want_item "$FRONTENDS" "$fe" || continue
        want_item "$KERNELS" "$kern" || continue
        local lbl wdir pir err_f gold
        lbl="$(fe_label "$kern")"
        gold="$(golden_chk "$kern")"
        wdir="$TMPD/${tname}_${kern}"
        pir="$wdir/prog.pir"
        err_f="$wdir/err.txt"

        if ! emit_fe_pir "$kern" "$ptgt" "$wdir" "$pir" "$err_f"; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (frontend)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            printf "%s\t%s\t%s\tpirc_O0\t0\t0\t\tBUILD_FAIL\n" "$tname" "$fe" "$kern" >> "$OUT_TSV"
            printf "%s\t%s\t%s\tpirc_O3\t0\t0\t\tBUILD_FAIL\n" "$tname" "$fe" "$kern" >> "$OUT_TSV"
            FAIL=$((FAIL + 1))
            continue
        fi

        local all_pirs=(${EXTRA_PIRS[@]+"${EXTRA_PIRS[@]}"} "$pir")
        local vfail=0
        for p in "${all_pirs[@]}"; do
            if ! "$PIRC" --target="$ptgt" --verify-hir "$p" >"$err_f" 2>&1; then
                vfail=1
                break
            fi
        done
        if [ "$vfail" -ne 0 ]; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (verify-hir)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            printf "%s\t%s\t%s\tpirc_O0\t0\t0\t\tVERIFY_FAIL\n" "$tname" "$fe" "$kern" >> "$OUT_TSV"
            printf "%s\t%s\t%s\tpirc_O3\t0\t0\t\tVERIFY_FAIL\n" "$tname" "$fe" "$kern" >> "$OUT_TSV"
            FAIL=$((FAIL + 1))
            continue
        fi

        local o0_objs=() o3_objs=()
        local o0_elf="$wdir/prog_O0.elf" o3_elf="$wdir/prog_O3.elf"
        local b0_ok=1 b3_ok=1
        local pidx=0
        for p in "${all_pirs[@]}"; do
            local po0="$wdir/u${pidx}_O0.o" po3="$wdir/u${pidx}_O3.o"
            if ! "$PIRC" --target="$ptgt" -O0 -c "$p" -o "$po0" >"$err_f" 2>&1; then
                b0_ok=0; break
            fi
            o0_objs+=("$po0")
            pidx=$((pidx + 1))
        done

        # Link -O0
        if [ "$b0_ok" -eq 0 ] || \
           ! "$PIRLD" --gc-sections $ld_flags -T "$ld_script" "$rt_s_o" "$harness_o" "${o0_objs[@]}" "$rt_c_o" -o "$o0_elf" >>"$err_f" 2>&1; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (build -O0)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            printf "%s\t%s\t%s\tpirc_O0\t0\t0\t\tBUILD_FAIL\n" "$tname" "$fe" "$kern" >> "$OUT_TSV"
            FAIL=$((FAIL + 1))
            continue
        fi

        # Compile & link -O3
        pidx=0
        for p in "${all_pirs[@]}"; do
            local po3="$wdir/u${pidx}_O3.o"
            if ! "$PIRC" --target="$ptgt" -O3 -c "$p" -o "$po3" >"$err_f" 2>&1; then
                b3_ok=0; break
            fi
            o3_objs+=("$po3")
            pidx=$((pidx + 1))
        done
        if [ "$b3_ok" -eq 0 ] || \
           ! "$PIRLD" --gc-sections $ld_flags -T "$ld_script" "$rt_s_o" "$harness_o" "${o3_objs[@]}" "$rt_c_o" -o "$o3_elf" >>"$err_f" 2>&1; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (build -O3)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            printf "%s\t%s\t%s\tpirc_O3\t0\t0\t\tBUILD_FAIL\n" "$tname" "$fe" "$kern" >> "$OUT_TSV"
            FAIL=$((FAIL + 1))
            continue
        fi

        local rc0 cyc0 ins0 chk0 rc3 cyc3 ins3 chk3
        read -r rc0 cyc0 ins0 chk0 <<< "$(run_elf_sim "$o0_elf" "${sim_cmd[@]}")"
        read -r rc3 cyc3 ins3 chk3 <<< "$(run_elf_sim "$o3_elf" "${sim_cmd[@]}")"

        local st0="OK" st3="OK"
        if [ "$rc0" -ne 0 ] || [ "$cyc0" -le 0 ] || [ "$chk0" = "NONE" ]; then
            st0="RUN_FAIL(rc=$rc0)"
        elif [ "$gold" != "AUTO" ] && [ "$chk0" != "$gold" ]; then
            st0="CHK_MISMATCH"
        fi
        if [ "$rc3" -ne 0 ] || [ "$cyc3" -le 0 ] || [ "$chk3" = "NONE" ]; then
            st3="RUN_FAIL(rc=$rc3)"
        elif [ "$chk0" != "$chk3" ] || { [ "$gold" != "AUTO" ] && [ "$chk3" != "$gold" ]; }; then
            st3="CHK_MISMATCH"
        elif [ "$cyc3" -gt "$cyc0" ]; then
            st3="REGRESSION"
        fi
        printf "%s\t%s\t%s\tpirc_O0\t%s\t%s\t%s\t%s\n" "$tname" "$fe" "$kern" "$cyc0" "$ins0" "$chk0" "$st0" >> "$OUT_TSV"
        printf "%s\t%s\t%s\tpirc_O3\t%s\t%s\t%s\t%s\n" "$tname" "$fe" "$kern" "$cyc3" "$ins3" "$chk3" "$st3" >> "$OUT_TSV"

        local ref_str="-" vs_ref="-" ref_err=""
        REF_NAME=""
        REF_OBJS=()
        if build_ref_objs "$tname" "$kern" "$wdir" "$err_f"; then
            if [ -n "$REF_NAME" ]; then
                local ref_elf="$wdir/ref_${REF_NAME}.elf"
                if "$PIRLD" --gc-sections $ld_flags -T "$ld_script" "$rt_s_o" "$harness_o" "${REF_OBJS[@]}" "$rt_c_o" -o "$ref_elf" >>"$err_f" 2>&1; then
                    local rcr cycr insr chkr
                    read -r rcr cycr insr chkr <<< "$(run_elf_sim "$ref_elf" "${sim_cmd[@]}")"
                    local exp_chk="$gold"
                    [ "$exp_chk" = "AUTO" ] && exp_chk="$chk3"
                    if [ "$rcr" -ne 0 ] || [ "$cycr" -le 0 ] || [ "$chkr" = "NONE" ]; then
                        ref_err="ref($REF_NAME) sim rc=$rcr chk=$chkr (exp=$exp_chk)"
                        printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\tRUN_FAIL(rc=%s)\n" \
                            "$tname" "$fe" "$kern" "$REF_NAME" "$cycr" "$insr" "$chkr" "$rcr" >> "$OUT_TSV"
                    elif [ "$chkr" != "$exp_chk" ]; then
                        ref_err="ref($REF_NAME) sim rc=$rcr chk=$chkr (exp=$exp_chk)"
                        printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\tCHK_MISMATCH\n" \
                            "$tname" "$fe" "$kern" "$REF_NAME" "$cycr" "$insr" "$chkr" >> "$OUT_TSV"
                    else
                        ref_str="${cycr} (${REF_NAME})"
                        if [ "$cyc3" -gt 0 ]; then
                            vs_ref="$(awk -v r="$cycr" -v p="$cyc3" 'BEGIN { printf "%.1f%%", 100.0 * r / p }')"
                        fi
                        printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\tOK\n" \
                            "$tname" "$fe" "$kern" "$REF_NAME" "$cycr" "$insr" "$chkr" >> "$OUT_TSV"
                    fi
                else
                    ref_err="ref($REF_NAME) link failed"
                    printf "%s\t%s\t%s\t%s\t0\t0\t\tLINK_FAIL\n" "$tname" "$fe" "$kern" "$REF_NAME" >> "$OUT_TSV"
                fi
            fi
        else
            ref_err="ref($REF_NAME) build failed"
            if [ -n "$REF_NAME" ]; then
                printf "%s\t%s\t%s\t%s\t0\t0\t\tBUILD_FAIL\n" "$tname" "$fe" "$kern" "$REF_NAME" >> "$OUT_TSV"
            fi
        fi

        local status="PASS"
        local detail=""
        if [ "$rc0" -ne 0 ] || [ "$cyc0" -le 0 ] || [ "$chk0" = "NONE" ]; then
            status="FAIL"
            detail="O0 sim failed (rc=$rc0 chk=$chk0)"
        elif [ "$rc3" -ne 0 ] || [ "$cyc3" -le 0 ] || [ "$chk3" = "NONE" ]; then
            status="FAIL"
            detail="O3 sim failed (rc=$rc3 chk=$chk3)"
        elif [ "$chk0" != "$chk3" ]; then
            status="FAIL"
            detail="O0($chk0) != O3($chk3)"
        elif [ "$gold" != "AUTO" ] && [ "$chk3" != "$gold" ]; then
            status="FAIL"
            detail="got $chk3 expected $gold"
        elif [ "$cyc3" -gt "$cyc0" ]; then
            status="FAIL"
            detail="O3 cycles ($cyc3) > O0 cycles ($cyc0)"
        elif [ -n "$ref_err" ]; then
            status="FAIL"
            detail="$ref_err"
        fi

        if [ "$vs_ref" = "-" ] && [ "$cyc0" -gt 0 ] && [ "$cyc3" -gt 0 ]; then
            vs_ref="$(awk -v a="$cyc0" -v b="$cyc3" 'BEGIN { printf "%.2fx*", a / b }')"
        fi

        if [ "$status" = "PASS" ]; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  PASS\n" "$lbl" "$chk3" "$cyc0" "$cyc3" "$ref_str" "$vs_ref"
            PASS=$((PASS + 1))
        else
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (%s)\n" "$lbl" "$chk3" "$cyc0" "$cyc3" "$ref_str" "$vs_ref" "$detail"
            [ -s "$err_f" ] && head -n 5 "$err_f" | sed 's/^/    /'
            FAIL=$((FAIL + 1))
        fi
    done
    echo ""
}

# 1. ARM Cortex-M4F (thumbv7em-none-eabihf)
if want_item "$TARGETS" cortex-m4f; then
    "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
        -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$TMPD/m4_rt_s.o"
    "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections \
        -c "$ROOT/runtime/pir_rt_thumb2.c" -o "$TMPD/m4_rt_c.o"
    "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections \
        -c "$SCRIPT_DIR/emb_fe_rt.c" -o "$TMPD/m4_harness.o"

    run_target_suite "cortex-m4f" "thumbv7em-none-eabihf" "" \
        "$ROOT/runtime/thumb2_mps2_an500.ld" \
        "$TMPD/m4_rt_s.o" "$TMPD/m4_rt_c.o" "$TMPD/m4_harness.o" \
        "$SIM_CM4" --cycles --max-steps 50000000
fi

# 2. ARM Cortex-M0 (thumbv6m-none-eabi)
if want_item "$TARGETS" cortex-m0; then
    sed 's/LENGTH = 16K/LENGTH = 512K/; s/LENGTH = 256K/LENGTH = 512K/' \
        "$ROOT/runtime/cortex_m0.ld" > "$TMPD/cm0.ld"
    "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -c "$ROOT/runtime/pir_rt_thumb1.S" -o "$TMPD/m0_rt_s.o"
    "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections \
        -c "$ROOT/runtime/pir_rt_thumb1.c" -o "$TMPD/m0_rt_c.o"
    "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections \
        -c "$SCRIPT_DIR/emb_fe_rt.c" -o "$TMPD/m0_harness.o"

    run_target_suite "cortex-m0" "thumbv6m-none-eabi" "" \
        "$TMPD/cm0.ld" \
        "$TMPD/m0_rt_s.o" "$TMPD/m0_rt_c.o" "$TMPD/m0_harness.o" \
        "$SIM_CM0" --cycles --max-steps 100000000
fi

# 3. RISC-V RV32IMAFC (riscv32imafc-unknown-elf)
if want_item "$TARGETS" rv32imafc; then
    "$CLANG" --target=riscv32-unknown-elf -march=rv32imafc -mabi=ilp32f -mno-relax \
        -c "$ROOT/runtime/pir_rt_rv32.S" -o "$TMPD/rvf_rt_s.o"
    "$CLANG" --target=riscv32-unknown-elf -march=rv32imafc -mabi=ilp32f -mno-relax \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections -DPIR_RT_NEED_GCC_FCMP=1 \
        -c "$ROOT/runtime/pir_rt_rv32.c" -o "$TMPD/rvf_rt_c.o"
    "$CLANG" --target=riscv32-unknown-elf -march=rv32imafc -mabi=ilp32f -mno-relax \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections \
        -c "$SCRIPT_DIR/emb_fe_rt.c" -o "$TMPD/rvf_harness.o"

    run_target_suite "rv32imafc" "riscv32imafc-unknown-elf" "-m elf32lriscv" \
        "$ROOT/runtime/rv32_virt.ld" \
        "$TMPD/rvf_rt_s.o" "$TMPD/rvf_rt_c.o" "$TMPD/rvf_harness.o" \
        "$SIM_RV" --cycles --arch=rv32imafc --max-steps 100000000
fi

# 4. RISC-V RV32IMAC (riscv32imac-unknown-elf)
if want_item "$TARGETS" rv32imac; then
    "$CLANG" --target=riscv32-unknown-elf -march=rv32imac -mabi=ilp32 -mno-relax \
        -c "$ROOT/runtime/pir_rt_rv32.S" -o "$TMPD/rvi_rt_s.o"
    "$CLANG" --target=riscv32-unknown-elf -march=rv32imac -mabi=ilp32 -mno-relax \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections -DPIR_RT_NEED_GCC_FCMP=1 \
        -c "$ROOT/runtime/pir_rt_rv32.c" -o "$TMPD/rvi_rt_c.o"
    "$CLANG" --target=riscv32-unknown-elf -march=rv32imac -mabi=ilp32 -mno-relax \
        -ffreestanding -fno-builtin -O2 -ffunction-sections -fdata-sections \
        -c "$SCRIPT_DIR/emb_fe_rt.c" -o "$TMPD/rvi_harness.o"

    run_target_suite "rv32imac" "riscv32imac-unknown-elf" "-m elf32lriscv" \
        "$ROOT/runtime/rv32_virt.ld" \
        "$TMPD/rvi_rt_s.o" "$TMPD/rvi_rt_c.o" "$TMPD/rvi_harness.o" \
        "$SIM_RV" --cycles --arch=rv32imac --max-steps 100000000
fi

"$STATS_REPORT" embedded-frontends "$OUT_TSV"
echo ""
echo "Results written to: $OUT_TSV"
echo "=== Summary: PASS=${PASS} FAIL=${FAIL} ==="
[ "$FAIL" -eq 0 ]
