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

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
PIRLD="${PIRLD:-$ROOT/build/pirld}"
TARGETS="${TARGETS:-all}"
FRONTENDS="${FRONTENDS:-all}"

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

# Auto-discover Alire/PATH GCC/GNAT cross toolchains for ARM & RISC-V
ARM_GNAT_ROOT=""
for d in "$HOME"/.local/share/alire/toolchains/gnat_arm_elf_*; do
    [ -x "$d/bin/arm-eabi-gcc" ] && ARM_GNAT_ROOT="$d"
done
RV_GNAT_ROOT=""
for d in "$HOME"/.local/share/alire/toolchains/gnat_riscv64_elf_*; do
    [ -x "$d/bin/riscv64-elf-gcc" ] && RV_GNAT_ROOT="$d"
done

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

golden_chk() {
    case "$1" in
        ada) echo "0x0257e062" ;;
        f77) echo "0x2fc31a28" ;;
        m2)  echo "0x5e57a932" ;;
        a68) echo "0x1ca2556e" ;;
    esac
}

fe_label() {
    case "$1" in
        ada) echo "ada83 (pid+ring)" ;;
        f77) echo "f77   (fir+mat4)" ;;
        m2)  echo "m2    (rtos+cfg)" ;;
        a68) echo "a68   (ella+net)" ;;
    esac
}

# Build exact cycle-accurate MCU simulators once
SIM_CM4="$TMPD/cm4_cycle_sim"
SIM_CM0="$TMPD/cm0_cycle_sim"
SIM_RV="$TMPD/rv_cycle_sim"

cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/bench_suite/sim/cm4_cycle_sim.c" -o "$SIM_CM4" -lm
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/benchmarks_embedded/cm0_cycle_sim.c" -o "$SIM_CM0"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/benchmarks_embedded/rv_cycle_sim.c" -o "$SIM_RV"

echo "=== Embedded MCU Frontend Suite (Ada 83 vs GNAT, F77 vs Flang, Modula-2, Algol 68) ==="
echo "  pirc     : $PIRC ($("$PIRC" --version))"
echo "  pirld    : $PIRLD"
echo "  clang    : $CLANG"
echo "  flang    : ${FLANG:-none}"
echo "  arm-gnat : ${ARM_GNAT_ROOT:+${ARM_GNAT_ROOT}/bin/arm-eabi-gcc}"
[ -z "$ARM_GNAT_ROOT" ] && echo "  arm-gnat : none"
echo "  rv-gnat  : ${RV_GNAT_ROOT:+${RV_GNAT_ROOT}/bin/riscv64-elf-gcc}"
[ -z "$RV_GNAT_ROOT" ] && echo "  rv-gnat  : none"
echo ""

# Emit PIR for one frontend targeting $tgt, appending the uniform @emb_fe_run adapter
emit_fe_pir() {
    local fe="$1" tgt="$2" wdir="$3" out_pir="$4" err_f="$5"
    local raw="$wdir/raw.pir"
    mkdir -p "$wdir"
    rm -f "$raw" "$out_pir"

    case "$fe" in
        ada)
            "$ADA_PIR" --pirc="$PIRC" --target="$tgt" --checks --emit-pir \
                -o "$raw" "$SCRIPT_DIR/ada_pid_ring.adb" >"$err_f" 2>&1 || return 1
            cat "$raw" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @emb_fe_run () : i32, cc "c"
entry:
    %r = call @ada__ada_emb_kernel__ret_integer()
    ret %r
.endproc
EOF
            ;;
        f77)
            "$F77_PIR" --target="$tgt" \
                -o "$raw" "$SCRIPT_DIR/f77_dsp_fir.f" >"$err_f" 2>&1 || return 1
            cat "$raw" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @emb_fe_run () : i32, cc "c"
entry:
    %r = call @f77emb_()
    ret %r
.endproc
EOF
            ;;
        m2)
            "$M2_PIR" --target="$tgt" --out-dir "$wdir" \
                "$SCRIPT_DIR/EmbM2.def" >"$err_f" 2>&1 || return 1
            "$M2_PIR" --target="$tgt" -I "$wdir" \
                -o "$raw" "$SCRIPT_DIR/EmbM2.mod" >>"$err_f" 2>&1 || return 1
            cat "$raw" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @emb_fe_run () : i32, cc "c"
entry:
    call @M2__EmbM2__init()
    %r = call @M2__EmbM2__EmbRun()
    ret %r
.endproc
EOF
            ;;
        a68)
            "$A68_PIR" --target="$tgt" --out-dir "$wdir" \
                -o "$raw" "$SCRIPT_DIR/emba68.a68" >"$err_f" 2>&1 || return 1
            local a68_fn
            a68_fn="$(grep -oE '@__a68_emba68_[A-Za-z0-9_]*embrun' "$raw" | head -n 1)"
            if [ -z "$a68_fn" ]; then
                echo "missing @__a68_emba68_*embrun symbol" >"$err_f"
                return 1
            fi
            cat "$raw" > "$out_pir"
            cat >> "$out_pir" <<EOF

.proc export @emb_fe_run () : i32, cc "c"
entry:
    call @__a68_init_emba68()
    %np = const.ptr null
    %r64 = call ${a68_fn}(%np)
    %r = trunc.i32 %r64
    ret %r
.endproc
EOF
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
    local tname="$1" fe="$2" wdir="$3" err_f="$4"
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
        cp "$SCRIPT_DIR/ada_pid_ring.adb" "$rdir/ada_emb_kernel.adb"
        cat > "$rdir/bridge.c" <<'EOF'
#include <stdint.h>
extern int _ada_ada_emb_kernel(void);
uint32_t emb_fe_run(void) { return (uint32_t)_ada_ada_emb_kernel(); }
EOF
        (cd "$rdir" && "$gnat_cc" -c -gnat83 -O3 "${gnat_flags[@]}" ada_emb_kernel.adb -o ada_emb_kernel.o) >"$err_f" 2>&1 || return 1
        "$CLANG" "${clang_tgt_flags[@]}" -ffreestanding -O2 -c "$rdir/bridge.c" -o "$rdir/bridge.o" >>"$err_f" 2>&1 || return 1
        REF_OBJS=("$rdir/ada_emb_kernel.o" "$rdir/bridge.o")
        return 0
    fi

    if [ "$fe" = "f77" ] && [ -n "$FLANG" ]; then
        REF_NAME="flang"
        # Flang 23 TargetRewrite handles 32-bit LE via i386-unknown-elf; lower the
        # resulting target-neutral LLVM IR to the exact MCU target with Clang -O3.
        "$FLANG" --target=i386-unknown-elf -O0 -emit-llvm -S "$SCRIPT_DIR/f77_dsp_fir.f" \
            -o "$rdir/f77.ll" >"$err_f" 2>&1 || return 1
        sed -e '/^target triple =/d' -e '/^target datalayout =/d' \
            -e 's/"target-cpu"="[^"]*"//g' -e 's/"target-features"="[^"]*"//g' \
            "$rdir/f77.ll" > "$rdir/f77_clean.ll"
        "$CLANG" -Wno-override-module "${clang_tgt_flags[@]}" -O3 -x ir \
            -c "$rdir/f77_clean.ll" -o "$rdir/f77.o" >>"$err_f" 2>&1 || return 1
        cat > "$rdir/bridge.c" <<'EOF'
#include <stdint.h>
extern int f77emb_(void);
uint32_t emb_fe_run(void) { return (uint32_t)f77emb_(); }
EOF
        "$CLANG" "${clang_tgt_flags[@]}" -ffreestanding -O2 -c "$rdir/bridge.c" -o "$rdir/bridge.o" >>"$err_f" 2>&1 || return 1
        REF_OBJS=("$rdir/f77.o" "$rdir/bridge.o")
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

    for fe in ada f77 m2 a68; do
        want_item "$FRONTENDS" "$fe" || continue
        local lbl wdir pir err_f gold
        lbl="$(fe_label "$fe")"
        gold="$(golden_chk "$fe")"
        wdir="$TMPD/${tname}_${fe}"
        pir="$wdir/prog.pir"
        err_f="$wdir/err.txt"

        if ! emit_fe_pir "$fe" "$ptgt" "$wdir" "$pir" "$err_f"; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (frontend)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            FAIL=$((FAIL + 1))
            continue
        fi

        if ! "$PIRC" --target="$ptgt" --verify-hir "$pir" >"$err_f" 2>&1; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (verify-hir)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            FAIL=$((FAIL + 1))
            continue
        fi

        local o0_obj="$wdir/prog_O0.o" o3_obj="$wdir/prog_O3.o"
        local o0_elf="$wdir/prog_O0.elf" o3_elf="$wdir/prog_O3.elf"

        # Compile & link -O0
        if ! "$PIRC" --target="$ptgt" -O0 -c "$pir" -o "$o0_obj" >"$err_f" 2>&1 || \
           ! "$PIRLD" --gc-sections $ld_flags -T "$ld_script" "$rt_s_o" "$harness_o" "$o0_obj" "$rt_c_o" -o "$o0_elf" >>"$err_f" 2>&1; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (build -O0)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            FAIL=$((FAIL + 1))
            continue
        fi

        # Compile & link -O3
        if ! "$PIRC" --target="$ptgt" -O3 -c "$pir" -o "$o3_obj" >"$err_f" 2>&1 || \
           ! "$PIRLD" --gc-sections $ld_flags -T "$ld_script" "$rt_s_o" "$harness_o" "$o3_obj" "$rt_c_o" -o "$o3_elf" >>"$err_f" 2>&1; then
            printf "  %-18s  %-10s  %10s  %10s  %17s  %7s  FAIL (build -O3)\n" "$lbl" "-" "-" "-" "-" "-"
            head -n 6 "$err_f" | sed 's/^/    /'
            FAIL=$((FAIL + 1))
            continue
        fi

        local rc0 cyc0 ins0 chk0 rc3 cyc3 ins3 chk3
        read -r rc0 cyc0 ins0 chk0 <<< "$(run_elf_sim "$o0_elf" "${sim_cmd[@]}")"
        read -r rc3 cyc3 ins3 chk3 <<< "$(run_elf_sim "$o3_elf" "${sim_cmd[@]}")"

        local ref_str="-" vs_ref="-" ref_err=""
        REF_NAME=""
        REF_OBJS=()
        if build_ref_objs "$tname" "$fe" "$wdir" "$err_f"; then
            if [ -n "$REF_NAME" ]; then
                local ref_elf="$wdir/ref_${REF_NAME}.elf"
                if "$PIRLD" --gc-sections $ld_flags -T "$ld_script" "$rt_s_o" "$harness_o" "${REF_OBJS[@]}" "$rt_c_o" -o "$ref_elf" >>"$err_f" 2>&1; then
                    local rcr cycr insr chkr
                    read -r rcr cycr insr chkr <<< "$(run_elf_sim "$ref_elf" "${sim_cmd[@]}")"
                    if [ "$rcr" -ne 0 ] || [ "$cycr" -le 0 ] || [ "$chkr" != "$gold" ]; then
                        ref_err="ref($REF_NAME) sim rc=$rcr chk=$chkr"
                    else
                        ref_str="${cycr} (${REF_NAME})"
                        if [ "$cyc3" -gt 0 ]; then
                            vs_ref="$(awk -v r="$cycr" -v p="$cyc3" 'BEGIN { printf "%.1f%%", 100.0 * r / p }')"
                        fi
                    fi
                else
                    ref_err="ref($REF_NAME) link failed"
                fi
            fi
        else
            ref_err="ref($REF_NAME) build failed"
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
        elif [ "$chk3" != "$gold" ]; then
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

echo "=== Summary: PASS=${PASS} FAIL=${FAIL} ==="
[ "$FAIL" -eq 0 ]
