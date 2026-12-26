#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Mainframe Fortran 77 Benchmark Suite Runner (x86_64 & AArch64):
#   Compares f77-pir/pirc against Flang and GNU gfortran on classic Netlib F77 libraries:
#     f77_blas (Netlib BLAS), f77_linpack (LINPACK+EISPACK),
#     f77_fftpack (FFTPACK), f77_minpack (MINPACK), f77_sparskit (CSR SpMV+CG),
#     f77_quadpack (QUADPACK), f77_rkf45 (ODE RKF45), f77_fitpack (Dierckx FITPACK),
#     f77_shallow (NCAR Shallow-Water 2D PDE), f77_odepack (LLNL DLSODE stiff ODE),
#     f77_fishpack (NCAR HWSCRT elliptic PDE), f77_lapack (LAPACK Cholesky+LU),
#     f77_eispack (EISPACK SVD+HQR2), f77_lbfgs (Nocedal L-BFGS),
#     f77_slatec (SLATEC FNLIB special functions),
#     f77_fishpack3d (NCAR HW3CRT/POIS3D 3D elliptic PDE),
#     f77_linpack_qr (LINPACK Cholesky DPOFA/DPOSL + Householder QR DQRDC/DQRSL)
#
# Env knobs:
#   ARCH=aarch64|x86_64   Target architecture (default: host arch)
#   OPT=-O2|-O3           Optimization level (default: -O3)
#   CAPS=...              Optional PIRC --caps profile (e.g., x86-64-v3)
#   LTO=0|1               Enable PIR cross-TU LTO merging for pirc (default: 0)
#   BENCHES=all|...       Space-separated subset (default: all)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
F77_PIR="${F77_PIR:-$ROOT/frontends/f77-pir/f77-pir}"
F77_RT="${F77_RT:-$ROOT/frontends/f77-pir/build/libf77rt.a}"
OPT="${OPT:--O3}"
CAPS="${CAPS:-}"
LTO="${LTO:-0}"
BENCHES="${BENCHES:-all}"
UP="$SUITE_DIR/.upstream"

ARCH="${ARCH:-$PIR_HOST_ARCH_NORM}"
case "$ARCH" in
    x86_64|x64|amd64) ARCH="x86_64" ;;
    arm64|aarch64)    ARCH="aarch64" ;;
esac

if [ "$PIR_HOST_OS" = "Darwin" ]; then
    TARGET="${ARCH}-apple-darwin"
    CC_ARCH_FLAGS=()
    RUN_PFX=()
    if [ "$ARCH" = "x86_64" ]; then
        CC_ARCH_FLAGS=(-arch x86_64)
        [ "$PIR_HOST_ARCH_NORM" = "aarch64" ] && RUN_PFX=(arch -x86_64)
    fi
else
    TARGET="${ARCH}-unknown-linux-gnu"
    CC_ARCH_FLAGS=()
    RUN_PFX=()
fi

# Discover flang and gfortran
if [ "${FLANG:-}" = "none" ]; then
    FLANG=""
elif [ -z "${FLANG:-}" ]; then
    FLANG="$(pir_find_tool /opt/homebrew/bin/flang /opt/homebrew/opt/flang/bin/flang flang flang-new || true)"
fi
if [ "${GFORTRAN:-}" = "none" ]; then
    GFORTRAN=""
elif [ -z "${GFORTRAN:-}" ]; then
    GFORTRAN="$(pir_find_tool /opt/homebrew/bin/gfortran-16 /opt/homebrew/bin/gfortran /usr/local/bin/gfortran gfortran || true)"
fi
# Skip native-only arm64 flang/gfortran when cross-targeting x86_64 on Apple Silicon
if [ "$PIR_HOST_OS" = "Darwin" ] && [ "$ARCH" = "x86_64" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
    FLANG=""
    GFORTRAN=""
fi

"$SUITE_DIR/fetch_upstream.sh" f77

# Ensure f77-pir runtime is built
if [ ! -f "$F77_RT" ]; then
    make -C "$ROOT/frontends/f77-pir"
fi

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/mainframe_f77_${ARCH}.tsv}"

TMPB="$(mktemp -d "${TMPDIR:-/tmp}/pirc_mff77.XXXXXX")"
trap 'rm -rf "$TMPB"' EXIT

STATS_REPORT="$TMPB/stats_report"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/lib/stats_report.c" -o "$STATS_REPORT" -lm

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

get_text_size() {
    local bin="$1"
    if [ "$PIR_HOST_OS" = "Darwin" ]; then
        size "$bin" 2>/dev/null | awk 'NR==2{print $1}' || echo 0
    else
        size -A "$bin" 2>/dev/null | awk '$1==".text"{print $2; found=1} END{if(!found) print 0}' || echo 0
    fi
}

# Build portable timer object
cc ${CC_ARCH_FLAGS[@]+"${CC_ARCH_FLAGS[@]}"} -O2 -c "$SCRIPT_DIR/f77_timer.c" -o "$TMPB/f77_timer.o"

# If cross-targeting x86_64 on arm64 macOS, also build an x86_64 libf77rt.a in TMPB
F77_RT_LINK="$F77_RT"
if [ "$PIR_HOST_OS" = "Darwin" ] && [ "$ARCH" = "x86_64" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
    cc -arch x86_64 -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -I"$ROOT/runtime" \
        -c "$ROOT/frontends/f77-pir/runtime/f77_pir_rt.c" -o "$TMPB/f77_pir_rt.o"
    cc -arch x86_64 -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -I"$ROOT/runtime" \
        -c "$ROOT/runtime/pir_rt.c" -o "$TMPB/pir_rt.o"
    cc -arch x86_64 -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -I"$ROOT/runtime" \
        -c "$ROOT/runtime/pir_os_posix.c" -o "$TMPB/pir_os.o"
    ar rcs "$TMPB/libf77rt_x64.a" "$TMPB/f77_pir_rt.o" "$TMPB/pir_rt.o" "$TMPB/pir_os.o"
    F77_RT_LINK="$TMPB/libf77rt_x64.a"
fi

compile_f77_bench() {
    local cname="$1"
    local out_bin="$2"
    shift 2
    local srcs=("$@")
    local odir="$TMPB/obj_${cname}_$(basename "$out_bin")"
    mkdir -p "$odir"
    local objs=()
    local idx=0

    case "$cname" in
        pirc)
            if [ "$LTO" = "1" ]; then
                local pirs=()
                for s in "${srcs[@]}"; do
                    idx=$((idx + 1))
                    local pir="$odir/f_${idx}.pir"
                    "$F77_PIR" "$s" -o "$pir" 2>"$TMPB/cerr.txt" || return 1
                    pirs+=("$pir")
                done
                local obj="$odir/merged_lto.o"
                "$PIRC" --target="$TARGET" ${CAPS:+--caps="$CAPS"} "$OPT" -c "${pirs[@]}" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                objs+=("$obj")
            else
                for s in "${srcs[@]}"; do
                    idx=$((idx + 1))
                    local pir="$odir/f_${idx}.pir"
                    local obj="$odir/f_${idx}.o"
                    "$F77_PIR" "$s" -o "$pir" 2>"$TMPB/cerr.txt" || return 1
                    "$PIRC" --target="$TARGET" ${CAPS:+--caps="$CAPS"} "$OPT" -c "$pir" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                    objs+=("$obj")
                done
            fi
            cc ${CC_ARCH_FLAGS[@]+"${CC_ARCH_FLAGS[@]}"} "${objs[@]}" "$TMPB/f77_timer.o" "$F77_RT_LINK" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
            ;;
        flang)
            local extra=()
            if [ "$ARCH" = "x86_64" ]; then case "$CAPS" in x86-64-v3|x86-64-v4|native) extra=(-march="$CAPS");; esac; fi
            "$FLANG" ${extra[@]+"${extra[@]}"} "$OPT" -ffixed-form "${srcs[@]}" "$TMPB/f77_timer.o" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
            ;;
        gfortran)
            local extra=()
            if [ "$ARCH" = "x86_64" ]; then case "$CAPS" in x86-64-v3|x86-64-v4|native) extra=(-march="$CAPS");; esac; fi
            "$GFORTRAN" ${extra[@]+"${extra[@]}"} "$OPT" -std=legacy -ffixed-form -fallow-argument-mismatch -w \
                "${srcs[@]}" "$TMPB/f77_timer.o" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
            ;;
    esac
}

echo "=== Mainframe Fortran 77 Benchmark Suite (arch=${ARCH}, opt=${OPT}, caps=${CAPS:-default}, lto=${LTO}) ==="
echo "  pirc    : $("$PIRC" --version)"
echo "  flang   : ${FLANG:-none}"
echo "  gfortran: ${GFORTRAN:-none}"
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

COMPILERS=(pirc)
[ -n "$FLANG" ]    && COMPILERS+=(flang)
[ -n "$GFORTRAN" ] && COMPILERS+=(gfortran)

run_one_f77() {
    local bname="$1"
    shift
    local ref_chk=""
    for comp in "${COMPILERS[@]}"; do
        local bin="$TMPB/${bname}_${comp}"
        if ! compile_f77_bench "$comp" "$bin" "$@"; then
            echo "  [$bname/$comp] BUILD FAIL:"
            head -n 8 "$TMPB/cerr.txt" | sed 's/^/    /'
            printf "%s\t%s\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" "$comp" >> "$OUT_TSV"
            continue
        fi
        local sz
        sz="$(get_text_size "$bin")"
        set +e
        local out
        out="$(${RUN_PFX[@]+"${RUN_PFX[@]}"} "$bin" 2>"$TMPB/rerr.txt")"
        local rc=$?
        set -e
        if [ "$rc" -ne 0 ]; then
            echo "  [$bname/$comp] RUN FAIL (rc=$rc)"
            cat "$TMPB/rerr.txt" | head -n 5 | sed 's/^/    /'
            printf "%s\t%s\t0\t0\t%s\t\tRUN_FAIL\n" "$bname" "$comp" "$sz" >> "$OUT_TSV"
            continue
        fi
        # Normalize whitespace around '=' from Fortran formatted output
        local clean
        clean="$(echo "$out" | sed -E 's/=[[:space:]]+/=/g')"
        local med min chk
        med="$(echo "$clean" | awk '{for(i=1;i<=NF;i++) if($i~/^MEDIAN_MS=/){sub(/^MEDIAN_MS=/,"",$i); print $i}}')"
        min="$(echo "$clean" | awk '{for(i=1;i<=NF;i++) if($i~/^MIN_MS=/){sub(/^MIN_MS=/,"",$i); print $i}}')"
        chk="$(echo "$clean" | awk '{for(i=1;i<=NF;i++) if($i~/^CHK=/){sub(/^CHK=/,"",$i); print $i}}')"
        local st="OK"
        if [ -z "$ref_chk" ]; then
            ref_chk="$chk"
        elif [ "$chk" != "$ref_chk" ]; then
            st="CHK_MISMATCH"
        fi
        printf "  %-14s %-8s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
            "$bname" "$comp" "$med" "$min" "$sz" "$chk" "$st"
        printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n" \
            "$bname" "$comp" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
    done
}

# 1. Netlib Reference BLAS
if want_bench f77_blas; then
    B="$UP/netlib_blas"
    run_one_f77 f77_blas \
        "$B/daxpy.f" "$B/ddot.f" "$B/dgemv.f" "$B/dgemm.f" "$B/sgemm.f" \
        "$B/dtrsm.f" "$B/lsame.f" "$SCRIPT_DIR/xerbla_f77.f" \
        "$SCRIPT_DIR/bench_blas.f"
fi

# 2. Netlib LINPACK + EISPACK
if want_bench f77_linpack; then
    B="$UP/netlib_blas"
    L="$UP/netlib_linpack"
    E="$UP/netlib_eispack"
    run_one_f77 f77_linpack \
        "$B/daxpy.f" "$B/ddot.f" "$B/dscal.f" "$B/idamax.f" \
        "$L/dgefa.f" "$L/dgesl.f" "$E/tql2.f" "$E/pythag.f" \
        "$SCRIPT_DIR/bench_linpack.f"
fi

# 3. Netlib FFTPACK
if want_bench f77_fftpack; then
    F="$UP/netlib_fftpack"
    run_one_f77 f77_fftpack \
        "$F/cffti.f" "$F/cffti1.f" "$F/cfftf.f" "$F/cfftf1.f" "$F/cfftb.f" "$F/cfftb1.f" \
        "$F/passf.f" "$F/passf2.f" "$F/passf3.f" "$F/passf4.f" "$F/passf5.f" \
        "$F/passb.f" "$F/passb2.f" "$F/passb3.f" "$F/passb4.f" "$F/passb5.f" \
        "$F/rffti.f" "$F/rffti1.f" "$F/rfftf.f" "$F/rfftf1.f" "$F/rfftb.f" "$F/rfftb1.f" \
        "$F/radf2.f" "$F/radf3.f" "$F/radf4.f" "$F/radf5.f" "$F/radfg.f" \
        "$F/radb2.f" "$F/radb3.f" "$F/radb4.f" "$F/radb5.f" "$F/radbg.f" \
        "$SCRIPT_DIR/bench_fftpack.f"
fi

# 4. Netlib MINPACK
if want_bench f77_minpack; then
    M="$UP/netlib_minpack"
    run_one_f77 f77_minpack \
        "$M/lmdif1.f" "$M/lmdif.f" "$M/lmpar.f" "$M/qrfac.f" "$M/qrsolv.f" \
        "$M/fdjac2.f" "$M/enorm.f" "$M/dpmpar.f" \
        "$SCRIPT_DIR/bench_minpack.f"
fi

# 5. SPARSKIT-style CSR SpMV + CG
if want_bench f77_sparskit; then
    run_one_f77 f77_sparskit "$SCRIPT_DIR/bench_sparskit.f"
fi

# 6. Netlib QUADPACK (DQAGS adaptive Gauss-Kronrod quadrature + Wynn epsilon)
if want_bench f77_quadpack; then
    Q="$UP/netlib_quadpack"
    run_one_f77 f77_quadpack \
        "$SCRIPT_DIR/d1mach_f77.f" \
        "$Q/dqags.f" "$Q/dqagse.f" "$Q/dqk21.f" "$Q/dqelg.f" "$Q/dqpsrt.f" \
        "$SCRIPT_DIR/bench_quadpack.f"
fi

# 7. Netlib ODE RKF45 (Runge-Kutta-Fehlberg 4(5) adaptive ODE solver)
if want_bench f77_rkf45; then
    O="$UP/netlib_ode"
    run_one_f77 f77_rkf45 \
        "$SCRIPT_DIR/d1mach_f77.f" \
        "$O/rkf45.f" \
        "$SCRIPT_DIR/bench_rkf45.f"
fi

# 8. Netlib Dierckx FITPACK (B-spline smoothing curve fit + evaluation)
if want_bench f77_fitpack; then
    D="$UP/netlib_dierckx"
    run_one_f77 f77_fitpack \
        "$D/curfit.f" "$D/fpcurf.f" "$D/splev.f" "$D/fpbspl.f" \
        "$D/fpback.f" "$D/fpgivs.f" "$D/fprota.f" "$D/fpdisc.f" \
        "$D/fpknot.f" "$D/fprati.f" "$D/fpchec.f" \
        "$SCRIPT_DIR/bench_fitpack.f"
fi

# 9. NCAR Shallow-Water 2D Atmospheric PDE Stencil
if want_bench f77_shallow; then
    run_one_f77 f77_shallow "$SCRIPT_DIR/bench_shallow.f"
fi

# 10. Netlib ODEPACK (LLNL DLSODE stiff BDF ODE solver)
if want_bench f77_odepack; then
    O="$UP/netlib_odepack"
    run_one_f77 f77_odepack \
        "$O/opkdmain.f" "$O/opkda1.f" "$O/opkda2.f" \
        "$SCRIPT_DIR/bench_odepack.f"
fi

# 11. Netlib FISHPACK (NCAR HWSCRT/GENBUN direct 2D elliptic PDE solver)
if want_bench f77_fishpack; then
    FP="$UP/netlib_fishpack"
    run_one_f77 f77_fishpack \
        "$FP/hwscrt.f" "$FP/genbun.f" "$FP/poisd2.f" "$FP/poisn2.f" \
        "$FP/poisp2.f" "$FP/cosgen.f" "$FP/merge.f" "$FP/tri3.f" \
        "$FP/trix.f" "$FP/pimach.f" "$FP/epmach.f" "$FP/store.f" \
        "$SCRIPT_DIR/bench_fishpack.f"
fi

# 12. Netlib LAPACK (blocked Level-3 BLAS Cholesky DPOTRF/DPOTRS + LU DGETRF/DGETRS)
if want_bench f77_lapack; then
    B="$UP/netlib_blas"
    B3="$UP/netlib_blas_l3"
    LP="$UP/netlib_lapack"
    LU="$UP/netlib_lapack_util"
    run_one_f77 f77_lapack \
        "$B/daxpy.f" "$B/ddot.f" "$B/dgemv.f" "$B/dgemm.f" "$B/dtrsm.f" \
        "$B/dscal.f" "$B/dswap.f" "$B/idamax.f" "$B/lsame.f" \
        "$B3/dsyrk.f" "$B3/dtrmm.f" "$B3/dger.f" "$B3/dtrsv.f" \
        "$SCRIPT_DIR/xerbla_f77.f" "$SCRIPT_DIR/lapack_aux_f77.f" \
        "$LP/dpotrf.f" "$LP/dpotf2.f" "$LP/dpotrs.f" \
        "$LP/dgetrf.f" "$LP/dgetf2.f" "$LP/dgetrs.f" "$LP/dlaswp.f" \
        "$LU/ilaenv.f" "$LU/ieeeck.f" "$LU/iparmq.f" \
        "$SCRIPT_DIR/bench_lapack.f"
fi

# 13. Netlib EISPACK (Golub-Reinsch SVD + unsymmetric QR eigenproblem HQR2)
if want_bench f77_eispack; then
    E0="$UP/netlib_eispack"
    E1="$UP/netlib_eispack_full"
    run_one_f77 f77_eispack \
        "$E0/pythag.f" "$E1/svd.f" "$E1/balanc.f" "$E1/elmhes.f" \
        "$E1/eltran.f" "$E1/hqr2.f" "$E1/balbak.f" "$E1/cdiv.f" \
        "$SCRIPT_DIR/bench_eispack.f"
fi

# 14. Netlib L-BFGS (Jorge Nocedal limited-memory quasi-Newton optimization)
if want_bench f77_lbfgs; then
    LB="$UP/netlib_lbfgs"
    run_one_f77 f77_lbfgs \
        "$LB/lbfgs.f" \
        "$SCRIPT_DIR/bench_lbfgs.f"
fi

# 15. Netlib SLATEC FNLIB (Bessel J0/J1/Y0/Y1, Gamma, Erf/Erfc, Airy Ai)
if want_bench f77_slatec; then
    SL="$UP/netlib_slatec_fn"
    run_one_f77 f77_slatec \
        "$SCRIPT_DIR/d1mach_f77.f" "$SCRIPT_DIR/slatec_stub_f77.f" \
        "$SL/dbesj0.f" "$SL/dbesj1.f" "$SL/dbesy0.f" "$SL/dbesy1.f" \
        "$SL/d9b0mp.f" "$SL/d9b1mp.f" "$SL/dcsevl.f" "$SL/initds.f" \
        "$SL/dgamma.f" "$SL/d9lgmc.f" "$SL/dgamlm.f" "$SL/dlgams.f" "$SL/dlngam.f" \
        "$SL/derf.f" "$SL/derfc.f" "$SL/dai.f" "$SL/d9aimp.f" "$SL/daie.f" \
        "$SCRIPT_DIR/bench_slatec.f"
fi

# 16. Netlib FISHPACK 3D (NCAR HW3CRT/POIS3D/POS3D1 direct 3D elliptic PDE solver)
if want_bench f77_fishpack3d; then
    FP3="$UP/netlib_fishpack3d"
    FP="$UP/netlib_fishpack"
    FF="$UP/netlib_fftpack"
    FSC="$UP/netlib_fftpack_sc"
    run_one_f77 f77_fishpack3d \
        "$FP3/hw3crt.f" "$FP3/pois3d.f" "$FP3/pos3d1.f" \
        "$FP/pimach.f" \
        "$FF/rffti.f" "$FF/rffti1.f" "$FF/rfftf.f" "$FF/rfftf1.f" \
        "$FF/rfftb.f" "$FF/rfftb1.f" \
        "$FF/radf2.f" "$FF/radf3.f" "$FF/radf4.f" "$FF/radf5.f" "$FF/radfg.f" \
        "$FF/radb2.f" "$FF/radb3.f" "$FF/radb4.f" "$FF/radb5.f" "$FF/radbg.f" \
        "$FSC/sint.f" "$FSC/sinti.f" "$FSC/cost.f" "$FSC/costi.f" \
        "$FSC/sinqf.f" "$FSC/sinqb.f" "$FSC/sinqi.f" \
        "$FSC/cosqf.f" "$FSC/cosqb.f" "$FSC/cosqi.f" \
        "$SCRIPT_DIR/fishpack3d_aux_f77.f" \
        "$SCRIPT_DIR/bench_fishpack3d.f"
fi

# 17. Netlib LINPACK Cholesky (DPOFA/DPOSL) + Householder QR (DQRDC/DQRSL)
if want_bench f77_linpack_qr; then
    B="$UP/netlib_blas"
    LQ="$UP/netlib_linpack_qr"
    run_one_f77 f77_linpack_qr \
        "$B/daxpy.f" "$B/ddot.f" "$B/dscal.f" "$B/dswap.f" \
        "$SCRIPT_DIR/linpack_qr_aux_f77.f" \
        "$LQ/dpofa.f" "$LQ/dposl.f" "$LQ/dqrdc.f" "$LQ/dqrsl.f" \
        "$SCRIPT_DIR/bench_linpack_qr.f"
fi

BASE_F="${FLANG:+flang}"
[ -z "$BASE_F" ] && BASE_F="${GFORTRAN:+gfortran}"
[ -z "$BASE_F" ] && BASE_F="pirc"
"$STATS_REPORT" mainframe "$OUT_TSV" "$BASE_F"
echo ""
echo "Results written to: $OUT_TSV"
