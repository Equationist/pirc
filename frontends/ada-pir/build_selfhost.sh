#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Self-hosting bootstrap builder for ada-pir + DIANA (pure Ada 83, zero GNAT deps).
# Usage:
#   build_selfhost.sh [out_dir] [--verify-stage2] [--install]
#
# Modes:
#   default          : Build one self-hosted stage from DIANA_BIN/DIANA2PIR/ADA83_BIND/RTL_IMG
#                      (with --verify-stage2: build two consecutive stages and assert 0-byte PIR fixed point)
#   --install        : Install final self-hosted binaries into frontends/diana/bin and bin/
#   --build-rtl <diana_bin> <rtl_dir> : Build an Ada 83 RTL library image using <diana_bin>
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ADA="$SCRIPT_DIR/ada-pir"
DIANA_DIR="$ROOT/frontends/diana"
DIANA_SRC="$DIANA_DIR/source"
DIANA_FE="$DIANA_DIR/frontend"
A83_SRC="$SCRIPT_DIR/src"
PIRC="${PIRC:-$ROOT/build/pirc}"

build_rtl_img() {
    _d_bin="$1"
    _rtl_dir="$2"
    rm -rf "${_rtl_dir}.tmp" "$_rtl_dir"
    mkdir -p "${_rtl_dir}.tmp/ADA__LIB"
    (
        cd "${_rtl_dir}.tmp"
        ln -sf "$_d_bin" exe
        cp "$DIANA_DIR/share/diana/data/PARSE.TBL" .
        cp "$DIANA_DIR/share/diana/data/DIANA.TBL" .
        cp "$DIANA_DIR/share/diana/data/ADA__LIB.CTL" .
        exe/loadgrmr >/dev/null
        rm -f PARSE.TBL DIANA.TBL
        mv '$$$.TMP' PARSE.VM
        cp "$SCRIPT_DIR/rtl/_standrd.aa" _standrd.aa
        sh "$DIANA_DIR/share/diana/scripts/makepre" >/dev/null
        for f in \
            "$SCRIPT_DIR/rtl/system.aa" \
            "$DIANA_DIR/share/diana/rtl/io__exc.aa" \
            "$SCRIPT_DIR/rtl/text_io.aa" \
            "$SCRIPT_DIR/rtl/seq__io.aa" \
            "$SCRIPT_DIR/rtl/dir__io.aa" \
            "$SCRIPT_DIR/rtl/low__io.aa" \
            "$SCRIPT_DIR/rtl/calendar.aa" \
            "$DIANA_DIR/share/diana/rtl/unc__dea.aa" \
            "$DIANA_DIR/share/diana/rtl/unc__con.aa"; do
            sh "$DIANA_DIR/share/diana/scripts/front" "$f" >/dev/null || exit 1
        done
        rm -f *.TMP _standrd.aa
        touch .ready
    )
    mv "${_rtl_dir}.tmp" "$_rtl_dir"
}

if [ "${1:-}" = "--build-rtl" ]; then
    if [ $# -ne 3 ]; then
        echo "Usage: build_selfhost.sh --build-rtl <diana_bin> <rtl_dir>" >&2
        exit 1
    fi
    build_rtl_img "$2" "$3"
    exit 0
fi

OUT_DIR="$SCRIPT_DIR/build/selfhost"
VERIFY_S2=0
DO_INSTALL=0

for arg in "$@"; do
    case "$arg" in
        --verify-stage2) VERIFY_S2=1 ;;
        --install)       DO_INSTALL=1 ;;
        -*)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
        *)
            OUT_DIR="$arg"
            ;;
    esac
done

mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

run_ada() {
    if [ -n "${TARGET:-}" ]; then
        set -- "--target=$TARGET" "$@"
    fi
    if [ -n "$_rt_dir" ]; then
        env DIANA_BIN="$_d_bin" DIANA2PIR="$_d2p" ADA83_BIND="$_abind" \
            RTL_IMG="$_rtl_img" ADA_RT_DIR="$_rt_dir" PIRC="$PIRC" \
            "$ADA" "$@"
    else
        env DIANA_BIN="$_d_bin" DIANA2PIR="$_d2p" ADA83_BIND="$_abind" \
            RTL_IMG="$_rtl_img" PIRC="$PIRC" \
            "$ADA" "$@"
    fi
}

build_stage() {
    _stage_dir="$1"
    _d_bin="$2"
    _d2p="$3"
    _abind="$4"
    _rtl_img="$5"
    _rt_dir="$6"
    _opt="${OPT:--O2}"

    rm -rf "$_stage_dir"
    mkdir -p "$_stage_dir/bin"
    _lib="$_stage_dir/lib"

    echo "[ada83-selfhost] Building DIANA runtime library into $_stage_dir ..."
    for f in \
        text2_i_.a userpk_.a userpk.a pageio_.a pageman_.a pageman.a \
        dianatb_.a dianama_.a dianaman.a diana_.a diana.a \
        grmrtbl_.a grmrops_.a grmrops.a printno_.a printnod.a; do
        run_ada "$_opt" -L "$_lib" -c "$DIANA_SRC/$f"
    done

    echo "[ada83-selfhost] Building DIANA frontend phases into $_stage_dir ..."
    # Fixed topological order for DIANA frontend specs (generic gensubs body compiled before instantiators!)
    for f in \
        parphase/src/ltype_.a \
        parphase/src/lscan_.a \
        parphase/src/set_dfl_.a \
        semphase/src/semglob_.a \
        semphase/src/gensubs_.a \
        semphase/src/chkstat_.a \
        semphase/src/evalnum_.a \
        semphase/src/fixwith_.a \
        semphase/src/homunit_.a \
        semphase/src/makenod_.a \
        semphase/src/prename_.a \
        semphase/src/setutil_.a \
        semphase/src/stmwalk_.a \
        semphase/src/uarith_.a \
        semphase/src/univops_.a \
        semphase/src/visutil_.a \
        semphase/src/attwalk_.a \
        semphase/src/defutil_.a \
        semphase/src/defwalk_.a \
        semphase/src/derived_.a \
        semphase/src/expreso_.a \
        semphase/src/exptype_.a \
        semphase/src/instant_.a \
        semphase/src/newsnam_.a \
        semphase/src/nodwalk_.a \
        semphase/src/prawalk_.a \
        semphase/src/prefcns_.a \
        semphase/src/redsubp_.a \
        semphase/src/repclau_.a \
        semphase/src/reqgene_.a \
        semphase/src/requtil_.a \
        semphase/src/aggreso_.a; do
        run_ada "$_opt" -L "$_lib" -c "$DIANA_FE/$f"
    done

    for f in \
        parphase/src/ltype.a \
        parphase/src/lscan.a \
        parphase/src/set_dflt.a \
        semphase/src/semglob.a \
        semphase/src/makenod.a \
        semphase/src/newsnam.a \
        semphase/src/defutil.a \
        semphase/src/setutil.a \
        semphase/src/visutil.a \
        semphase/src/univops.a \
        semphase/src/uarith.a \
        semphase/src/evalnum.a \
        semphase/src/exptype.a \
        semphase/src/expreso.a \
        semphase/src/aggreso.a \
        semphase/src/redsubp.a \
        semphase/src/chkstat.a \
        semphase/src/attwalk.a \
        semphase/src/defwalk.a \
        semphase/src/derived.a \
        semphase/src/fixwith.a \
        semphase/src/gensubs.a \
        semphase/src/homunit.a \
        semphase/src/instant.a \
        semphase/src/nodwalk.a \
        semphase/src/prawalk.a \
        semphase/src/prefcns.a \
        semphase/src/repclau.a \
        semphase/src/requtil.a \
        semphase/src/stmwalk.a \
        errphase/src/errphase.a \
        semphase/src/fixpre.a \
        libphase/src/libphase.a \
        loadgrmr/src/loadgrmr.a \
        parphase/src/parphase.a \
        prettydi/src/prettydi.a \
        semphase/src/semphase.a \
        writelib/src/writelib.a; do
        run_ada "$_opt" -L "$_lib" -c "$DIANA_FE/$f"
    done

    echo "[ada83-selfhost] Building pure-Ada 83 support library + diana2pir + ada83_bind ..."
    # Generic bodies must be compiled before instantiators (LRM 10.3)
    for u in a83_bits a83_strings a83_os a83_vectors a83_hash_maps a83_hash_sets; do
        run_ada "$_opt" -L "$_lib" -c "$A83_SRC/${u}.ads"
        run_ada "$_opt" -L "$_lib" -c "$A83_SRC/${u}.adb"
    done

    A83_UNITS="ada_sym_util pir_emit diana_util lib_binder cg_state \
cg_expr cg_expr_alloc cg_expr_arrays cg_expr_attr cg_expr_call \
cg_expr_checks cg_expr_composite cg_expr_ops cg_expr_rtl cg_expr_scalar cg_expr_tasking \
cg_stmt cg_stmt_decls cg_stmt_generics cg_stmt_subps"

    for u in $A83_UNITS; do
        run_ada "$_opt" -L "$_lib" -c "$A83_SRC/${u}.ads"
    done
    for u in $A83_UNITS; do
        run_ada "$_opt" -L "$_lib" -c "$A83_SRC/${u}.adb"
    done
    run_ada "$_opt" -L "$_lib" -c "$A83_SRC/ada83_bind.adb"
    run_ada "$_opt" -L "$_lib" -c "$A83_SRC/diana2pir.adb"

    echo "[ada83-selfhost] Binding & linking all 10 self-hosted Ada 83 executables ..."
    for prog in errphase fixpre libphase loadgrmr parphase prettydi semphase writelib ada83_bind diana2pir; do
        run_ada "$_opt" -L "$_lib" --bind "$prog" -o "$_stage_dir/bin/$prog"
    done
}

compare_stages() {
    _a_dir="$1"
    _b_dir="$2"
    _label="$3"
    echo "=== [ada83-selfhost] Comparing $_label generated PIR (fixed-point check) ==="
    _diff_fail=0
    _count=0
    for pf in "$_a_dir"/lib/objs/unit_*.pir; do
        [ -f "$pf" ] || continue
        _count=$((_count + 1))
        _bn="$(basename "$pf")"
        if ! diff -q "$pf" "$_b_dir/lib/objs/$_bn" >/dev/null; then
            echo "MISMATCH in $_bn!" >&2
            diff -u "$pf" "$_b_dir/lib/objs/$_bn" | head -n 40 >&2 || true
            _diff_fail=1
        fi
    done
    if [ "$_count" -eq 0 ]; then
        echo "FAIL: no unit_*.pir files found in $_a_dir/lib/objs!" >&2
        exit 1
    fi
    if [ "$_diff_fail" -ne 0 ]; then
        echo "FAIL: $_label PIR mismatch!" >&2
        exit 1
    fi
    echo "=== PASS: $_label BIT-EXACT PIR FIXED POINT ACROSS ALL $_count UNITS! ==="
}

FINAL_BIN=""
S0_DIANA="${DIANA_BIN:-$ROOT/frontends/diana/bin}"
S0_D2P="${DIANA2PIR:-$SCRIPT_DIR/bin/diana2pir}"
S0_BIND="${ADA83_BIND:-$SCRIPT_DIR/bin/ada83_bind}"
S0_RTL="${RTL_IMG:-$SCRIPT_DIR/build/rtl_lib}"
S0_RT_DIR="${ADA_RT_DIR:-}"

if [ "$VERIFY_S2" -eq 1 ]; then
    S1_DIR="$OUT_DIR/stage1"
    S2_DIR="$OUT_DIR/stage2"
    echo "=== [ada83-selfhost] Native Stage 2 -> Stage 3 ==="
    build_stage "$S1_DIR" "$S0_DIANA" "$S0_D2P" "$S0_BIND" "$S0_RTL" "$S0_RT_DIR"
    echo "=== [ada83-selfhost] Native Stage 3 -> Stage 4 (100% self-hosted!) ==="
    build_stage "$S2_DIR" "$S1_DIR/bin" "$S1_DIR/bin/diana2pir" "$S1_DIR/bin/ada83_bind" "$S0_RTL" "$S0_RT_DIR"
    compare_stages "$S1_DIR" "$S2_DIR" "Stage 3 vs Stage 4"
    FINAL_BIN="$S2_DIR/bin"
else
    build_stage "$OUT_DIR" "$S0_DIANA" "$S0_D2P" "$S0_BIND" "$S0_RTL" "$S0_RT_DIR"
    FINAL_BIN="$OUT_DIR/bin"
fi

if [ "$DO_INSTALL" -eq 1 ]; then
    echo "[ada83-selfhost] Installing self-hosted binaries from $FINAL_BIN ..."
    mkdir -p "$DIANA_DIR/bin" "$SCRIPT_DIR/bin"
    for p in errphase fixpre libphase loadgrmr parphase prettydi semphase writelib; do
        cp "$FINAL_BIN/$p" "$DIANA_DIR/bin/$p"
    done
    cp "$FINAL_BIN/diana2pir" "$SCRIPT_DIR/bin/diana2pir"
    cp "$FINAL_BIN/ada83_bind" "$SCRIPT_DIR/bin/ada83_bind"
fi
