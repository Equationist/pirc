#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Self-hosting bootstrap builder for ada83-pir + DIANA (pure Ada 83, zero GNAT deps).
# Usage:
#   build_selfhost.sh [out_dir] [--verify-stage2] [--install]
#
# Modes:
#   default          : Stage 0 (current bin/ or DIANA_BIN/DIANA2PIR/ADA83_BIND) -> Stage 1
#                      (with --verify-stage2: Stage 1 -> Stage 2, asserts Stage 1 == Stage 2 PIR)
#   --install        : Install final self-hosted binaries into frontends/diana/bin and bin/
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ADA="$SCRIPT_DIR/ada83-pir"
DIANA_DIR="$ROOT/frontends/diana"
DIANA_SRC="$DIANA_DIR/source"
DIANA_FE="$DIANA_DIR/frontend"
A83_SRC="$SCRIPT_DIR/src"
PIRC="${PIRC:-$ROOT/build/pirc}"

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

build_rtl_img() {
    local d_bin="$1"
    local rtl_dir="$2"
    rm -rf "${rtl_dir}.tmp" "$rtl_dir"
    mkdir -p "${rtl_dir}.tmp/ADA__LIB"
    (
        cd "${rtl_dir}.tmp"
        ln -sf "$d_bin" exe
        cp "$DIANA_DIR/share/diana/data/PARSE.TBL" .
        cp "$DIANA_DIR/share/diana/data/DIANA.TBL" .
        cp "$DIANA_DIR/share/diana/data/ADA__LIB.CTL" .
        exe/loadgrmr >/dev/null
        rm -f PARSE.TBL DIANA.TBL
        mv '$$$$$$.TMP' PARSE.VM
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
    mv "${rtl_dir}.tmp" "$rtl_dir"
}

build_stage() {
    local stage_dir="$1"
    local d_bin="$2"
    local d2p="$3"
    local abind="$4"
    local rtl_img="$5"
    local opt="${OPT:--O2}"

    rm -rf "$stage_dir"
    mkdir -p "$stage_dir/bin"
    local lib="$stage_dir/lib"

    local env_cmd=(env DIANA_BIN="$d_bin" DIANA2PIR="$d2p" ADA83_BIND="$abind" RTL_IMG="$rtl_img")

    echo "[ada83-selfhost] Building DIANA runtime library into $stage_dir ..."
    for f in \
        text2_i_.a userpk_.a userpk.a pageio_.a pageman_.a pageman.a \
        dianatb_.a dianama_.a dianaman.a diana_.a diana.a \
        grmrtbl_.a grmrops_.a grmrops.a printno_.a printnod.a; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$DIANA_SRC/$f"
    done

    echo "[ada83-selfhost] Building DIANA frontend phases into $stage_dir ..."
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
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$DIANA_FE/$f"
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
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$DIANA_FE/$f"
    done

    echo "[ada83-selfhost] Building pure-Ada 83 support library + diana2pir + ada83_bind ..."
    # Generic bodies must be compiled before instantiators (LRM 10.3)
    for u in a83_bits a83_strings a83_os a83_vectors a83_hash_maps a83_hash_sets; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$A83_SRC/${u}.ads"
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$A83_SRC/${u}.adb"
    done

    local units=(
        ada_sym_util pir_emit diana_util lib_binder cg_state
        cg_expr cg_expr_alloc cg_expr_arrays cg_expr_attr cg_expr_call
        cg_expr_checks cg_expr_composite cg_expr_ops cg_expr_rtl cg_expr_scalar cg_expr_tasking
        cg_stmt cg_stmt_decls cg_stmt_generics cg_stmt_subps
    )
    for u in "${units[@]}"; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$A83_SRC/${u}.ads"
    done
    for u in "${units[@]}"; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$A83_SRC/${u}.adb"
    done
    "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$A83_SRC/ada83_bind.adb"
    "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$A83_SRC/diana2pir.adb"

    echo "[ada83-selfhost] Binding & linking all 10 self-hosted Ada 83 executables ..."
    for prog in errphase fixpre libphase loadgrmr parphase prettydi semphase writelib ada83_bind diana2pir; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" --bind "$prog" -o "$stage_dir/bin/$prog"
    done
}

compare_stages() {
    local a_dir="$1"
    local b_dir="$2"
    local label="$3"
    echo "=== [ada83-selfhost] Comparing $label generated PIR (fixed-point check) ==="
    local diff_fail=0
    for pf in "$a_dir"/lib/objs/unit_*.pir; do
        local bn
        bn="$(basename "$pf")"
        if ! diff -q "$pf" "$b_dir/lib/objs/$bn" >/dev/null; then
            echo "MISMATCH in $bn!" >&2
            diff -u "$pf" "$b_dir/lib/objs/$bn" | head -n 40 >&2 || true
            diff_fail=1
        fi
    done
    if [ "$diff_fail" -ne 0 ]; then
        echo "FAIL: $label PIR mismatch!" >&2
        exit 1
    fi
    echo "=== PASS: $label BIT-EXACT PIR FIXED POINT ACROSS ALL $(ls "$a_dir"/lib/objs/unit_*.pir | wc -l | tr -d ' ') UNITS! ==="
}

FINAL_BIN=""
S0_DIANA="${DIANA_BIN:-$ROOT/frontends/diana/bin}"
S0_D2P="${DIANA2PIR:-$SCRIPT_DIR/bin/diana2pir}"
S0_BIND="${ADA83_BIND:-$SCRIPT_DIR/bin/ada83_bind}"
S0_RTL="${RTL_IMG:-$SCRIPT_DIR/build/rtl_lib}"

if [ "$VERIFY_S2" -eq 1 ]; then
    S1_DIR="$OUT_DIR/stage1"
    S2_DIR="$OUT_DIR/stage2"
    echo "=== [ada83-selfhost] Stage 0 -> Stage 1 ==="
    build_stage "$S1_DIR" "$S0_DIANA" "$S0_D2P" "$S0_BIND" "$S0_RTL"
    echo "=== [ada83-selfhost] Stage 1 -> Stage 2 (100% self-hosted!) ==="
    build_stage "$S2_DIR" "$S1_DIR/bin" "$S1_DIR/bin/diana2pir" "$S1_DIR/bin/ada83_bind" "$S0_RTL"
    compare_stages "$S1_DIR" "$S2_DIR" "Stage 1 vs Stage 2"
    FINAL_BIN="$S2_DIR/bin"
else
    build_stage "$OUT_DIR" "$S0_DIANA" "$S0_D2P" "$S0_BIND" "$S0_RTL"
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
