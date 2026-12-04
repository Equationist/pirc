#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Self-hosting bootstrap builder for ada83-pir + DIANA (pure Ada 83, zero GNAT deps).
# Usage:
#   build_selfhost.sh <out_dir> [--verify-stage2]
#
# Uses DIANA_BIN, DIANA2PIR, ADA83_BIND env overrides if set (defaults to current bin/).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ADA="$SCRIPT_DIR/ada83-pir"
DIANA_SRC="$ROOT/frontends/diana/source"
DIANA_FE="$ROOT/frontends/diana/frontend"
A83_SRC="$SCRIPT_DIR/src"

OUT_DIR="${1:-$SCRIPT_DIR/build/selfhost}"
mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"
VERIFY_S2=0
if [ "${2:-}" = "--verify-stage2" ]; then
    VERIFY_S2=1
fi

build_stage() {
    local stage_dir="$1"
    local d_bin="$2"
    local d2p="$3"
    local abind="$4"
    local opt="${OPT:--O2}"

    rm -rf "$stage_dir"
    mkdir -p "$stage_dir/bin"
    local lib="$stage_dir/lib"

    local env_cmd=(env DIANA_BIN="$d_bin" DIANA2PIR="$d2p" ADA83_BIND="$abind")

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

S0_DIANA="${DIANA_BIN:-$ROOT/frontends/diana/bin}"
S0_D2P="${DIANA2PIR:-$SCRIPT_DIR/bin/diana2pir}"
S0_BIND="${ADA83_BIND:-$SCRIPT_DIR/bin/ada83_bind}"

if [ "$VERIFY_S2" -eq 1 ]; then
    S1_DIR="$OUT_DIR/stage1"
    S2_DIR="$OUT_DIR/stage2"
    echo "=== [ada83-selfhost] Stage 0 -> Stage 1 ==="
    build_stage "$S1_DIR" "$S0_DIANA" "$S0_D2P" "$S0_BIND"
    echo "=== [ada83-selfhost] Stage 1 -> Stage 2 (100% self-hosted!) ==="
    build_stage "$S2_DIR" "$S1_DIR/bin" "$S1_DIR/bin/diana2pir" "$S1_DIR/bin/ada83_bind"
    echo "=== [ada83-selfhost] Comparing Stage 1 vs Stage 2 generated PIR (fixed-point check) ==="
    DIFF_FAIL=0
    for pf in "$S1_DIR"/lib/objs/unit_*.pir; do
        bn="$(basename "$pf")"
        if ! diff -q "$pf" "$S2_DIR/lib/objs/$bn" >/dev/null; then
            echo "MISMATCH in $bn!" >&2
            diff -u "$pf" "$S2_DIR/lib/objs/$bn" | head -n 40 >&2 || true
            DIFF_FAIL=1
        fi
    done
    if [ "$DIFF_FAIL" -ne 0 ]; then
        echo "FAIL: Stage 1 vs Stage 2 PIR mismatch!" >&2
        exit 1
    fi
    echo "=== PASS: Stage 1 == Stage 2 BIT-EXACT PIR FIXED POINT ACROSS ALL $(ls "$S1_DIR"/lib/objs/unit_*.pir | wc -l | tr -d ' ') UNITS! ==="
else
    build_stage "$OUT_DIR" "$S0_DIANA" "$S0_D2P" "$S0_BIND"
fi
