#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Self-hosting bootstrap builder for ada95-pir (pure Ada 95, zero GNAT deps).
# Usage:
#   build_selfhost.sh <out_dir> [--verify-stage2]
#
# Uses ADA95C and ADA95_BIND env overrides if set (defaults to current bin/).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ADA="$SCRIPT_DIR/ada95-pir"
SRC="$SCRIPT_DIR/src"

OUT_DIR="${1:-$SCRIPT_DIR/build/selfhost}"
mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"
VERIFY_S2=0
if [ "${2:-}" = "--verify-stage2" ]; then
    VERIFY_S2=1
fi

build_stage() {
    local stage_dir="$1"
    local a95c="$2"
    local abind="$3"
    local opt="${OPT:--O2}"

    rm -rf "$stage_dir"
    mkdir -p "$stage_dir/bin"
    local lib="$stage_dir/lib"

    local env_cmd=(env ADA95C="$a95c" ADA95_BIND="$abind")

    echo "[ada95-selfhost] Building pure-Ada 95 support library into $stage_dir ..."
    # Generic bodies must be compiled before instantiators (RM 10.1.4 / 10.3)
    for f in \
        support/a95_containers.ads \
        support/a95_containers.adb \
        support/a95_os.ads \
        support/a95_os.adb \
        support/a95_containers-vectors.ads \
        support/a95_containers-vectors.adb \
        support/a95_containers-hashed_maps.ads \
        support/a95_containers-hashed_maps.adb \
        support/a95_containers-hashed_sets.ads \
        support/a95_containers-hashed_sets.adb \
        asis/a95_ids.ads \
        support/a95_containers-string_maps.ads \
        support/a95_containers-string_maps.adb; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$SRC/$f"
    done

    echo "[ada95-selfhost] Building ASIS + frontend + semantic + codegen specs ..."
    for f in \
        frontend/a95_diag.ads \
        codegen/a95_lib.ads \
        frontend/a95_univ.ads \
        asis/asis.ads \
        codegen/pir_emit.ads \
        asis/asis-ada_environments.ads \
        asis/asis-clauses.ads \
        asis/asis-declarations.ads \
        asis/asis-definitions.ads \
        asis/asis-elements.ads \
        asis/asis-errors.ads \
        asis/asis-exceptions.ads \
        asis/asis-expressions.ads \
        asis/asis-ids.ads \
        asis/asis-iterator.ads \
        asis/asis-statements.ads \
        asis/asis-store.ads \
        asis/asis-text.ads \
        frontend/a95_lexer.ads \
        sem/a95_sem.ads \
        asis/asis-ada_environments-containers.ads \
        asis/asis-implementation.ads \
        codegen/a95_cg_state.ads \
        frontend/a95_parser.ads \
        sem/a95_sem-decls.ads \
        sem/a95_sem-exprs.ads \
        sem/a95_sem-generics.ads \
        sem/a95_sem-scopes.ads \
        sem/a95_sem-stmts.ads \
        sem/a95_sem-types.ads \
        asis/asis-compilation_units.ads \
        asis/asis-implementation-permissions.ads \
        codegen/a95_cg_expr.ads \
        codegen/a95_cg_stmt.ads \
        frontend/a95_parser-decls.ads \
        frontend/a95_parser-exprs.ads \
        frontend/a95_parser-stmts.ads \
        asis/asis-compilation_units-relations.ads \
        asis/asis-compilation_units-times.ads \
        codegen/a95_cg_expr-arrays.ads \
        codegen/a95_cg_expr-attrs.ads \
        codegen/a95_cg_expr-call.ads \
        codegen/a95_cg_expr-composite.ads \
        codegen/a95_cg_stmt-conc.ads \
        codegen/a95_cg_stmt-decls.ads; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$SRC/$f"
    done

    echo "[ada95-selfhost] Building ASIS + frontend + semantic + codegen bodies + tools ..."
    for f in \
        asis/a95_ids.adb \
        frontend/a95_diag.adb \
        codegen/a95_lib.adb \
        frontend/a95_univ.adb \
        codegen/pir_emit.adb \
        asis/asis-ada_environments.adb \
        asis/asis-clauses.adb \
        asis/asis-declarations.adb \
        asis/asis-definitions.adb \
        asis/asis-elements.adb \
        asis/asis-expressions.adb \
        asis/asis-ids.adb \
        asis/asis-iterator.adb \
        asis/asis-statements.adb \
        asis/asis-store.adb \
        asis/asis-text.adb \
        frontend/a95_lexer.adb \
        sem/a95_sem.adb \
        asis/asis-ada_environments-containers.adb \
        asis/asis-implementation.adb \
        codegen/a95_cg_state.adb \
        frontend/a95_parser.adb \
        sem/a95_sem-decls.adb \
        sem/a95_sem-exprs.adb \
        sem/a95_sem-generics.adb \
        sem/a95_sem-scopes.adb \
        sem/a95_sem-stmts.adb \
        sem/a95_sem-types.adb \
        asis/asis-compilation_units.adb \
        asis/asis-implementation-permissions.adb \
        codegen/a95_cg_expr.adb \
        codegen/a95_cg_stmt.adb \
        frontend/a95_parser-decls.adb \
        frontend/a95_parser-exprs.adb \
        frontend/a95_parser-stmts.adb \
        asis/asis-compilation_units-relations.adb \
        asis/asis-compilation_units-times.adb \
        codegen/a95_cg_expr-arrays.adb \
        codegen/a95_cg_expr-attrs.adb \
        codegen/a95_cg_expr-call.adb \
        codegen/a95_cg_expr-composite.adb \
        codegen/a95_cg_stmt-conc.adb \
        codegen/a95_cg_stmt-decls.adb \
        tools/ada95_bind.adb \
        tools/ada95c.adb; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" -c "$SRC/$f"
    done

    echo "[ada95-selfhost] Binding & linking self-hosted ada95c and ada95_bind ..."
    for prog in ada95_bind ada95c; do
        "${env_cmd[@]}" "$ADA" "$opt" -L "$lib" --bind "$prog" -o "$stage_dir/bin/$prog"
    done
}

S0_A95C="${ADA95C:-$SCRIPT_DIR/bin/ada95c}"
S0_BIND="${ADA95_BIND:-$SCRIPT_DIR/bin/ada95_bind}"

if [ "$VERIFY_S2" -eq 1 ]; then
    S1_DIR="$OUT_DIR/stage1"
    S2_DIR="$OUT_DIR/stage2"
    echo "=== [ada95-selfhost] Stage 0 -> Stage 1 ==="
    build_stage "$S1_DIR" "$S0_A95C" "$S0_BIND"
    echo "=== [ada95-selfhost] Stage 1 -> Stage 2 (100% self-hosted!) ==="
    build_stage "$S2_DIR" "$S1_DIR/bin/ada95c" "$S1_DIR/bin/ada95_bind"
    echo "=== [ada95-selfhost] Comparing Stage 1 vs Stage 2 generated PIR (fixed-point check) ==="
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
    build_stage "$OUT_DIR" "$S0_A95C" "$S0_BIND"
fi
