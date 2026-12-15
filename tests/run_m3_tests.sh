#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

set -eu

PIRC="${1:?usage: run_m3_tests.sh <pirc-bin>}"
TMP_ERR="$(mktemp "${TMPDIR:-/tmp}/pirc_m3_err.XXXXXX")"
trap 'rm -f build/m3_lir.pir build/m3_lir2.pir "$TMP_ERR"' EXIT

echo "[M3 gate] Checking aggregate layout & LIR lowering in tests/lowering_layout/*.pir..."
for f in tests/lowering_layout/*.pir; do
    echo "  LAYOUT $f"
    layout_out=$("$PIRC" --dump-layout "$f")
    # Verify every EXPECT_LAYOUT line matches computed layout
    sed -n 's|^; EXPECT_LAYOUT: ||p' "$f" | tr -d '\r' | while IFS= read -r want; do
        if ! printf '%s\n' "$layout_out" | grep -Fqx "$want"; then
            echo "FAIL: $f layout mismatch"
            echo "  expected line: $want"
            echo "  actual output:"
            printf '%s\n' "$layout_out"
            exit 1
        fi
    done

    # Emit LIR, verify emitted LIR round-trips cleanly through --verify-lir
    "$PIRC" --emit-lir "$f" > build/m3_lir.pir
    "$PIRC" --verify-lir --print build/m3_lir.pir > build/m3_lir2.pir
    diff -u build/m3_lir.pir build/m3_lir2.pir

    # Check EXPECT_GLOBAL_LIR directives if present
    sed -n 's|^; EXPECT_GLOBAL_LIR: ||p' "$f" | tr -d '\r' | while IFS= read -r gspec; do
        gname=$(printf '%s' "$gspec" | awk '{print $1}')
        gbytes=$(printf '%s' "$gspec" | sed -n 's/.*bytes=\([0-9]*\).*/\1/p')
        galign=$(printf '%s' "$gspec" | sed -n 's/.*align=\([0-9]*\).*/\1/p')
        want_hdr=".data $gname, align $galign"
        if ! awk -v hdr="$want_hdr" -v bytes="$gbytes" '
            $0 == hdr { in_g = 1; next }
            in_g && $1 == ".zero" && $2 == bytes { got_zero = 1; next }
            in_g && $1 == ".enddata" { if (got_zero) found = 1; in_g = 0; got_zero = 0; next }
            in_g { in_g = 0; got_zero = 0 }
            END { exit !found }
        ' build/m3_lir.pir; then
            echo "FAIL: $f missing flattened global '$want_hdr' / '.zero $gbytes' / '.enddata'"
            cat build/m3_lir.pir
            exit 1
        fi
    done
done

echo "[M3 gate] Running HIR -> LIR -> interp differential tests across default/scalar/minimal/avx2..."
for f in tests/hir_exec/*.pir; do
    exp=$(sed -n 's|^; EXPECT_RET: ||p' "$f" | tr -d '\r' | head -n 1)
    if [ -z "$exp" ]; then exp=0; fi
    profiles="default scalar minimal"
    if grep -q "TEST_SIMD_CAPS:.*256" "$f"; then
        profiles="avx2 default scalar minimal"
    fi
    for prof in $profiles; do
        echo "  HIR ($prof) $f"
        # Verify emitted LIR passes standalone --verify-lir and round-trips
        "$PIRC" --emit-lir --caps="$prof" "$f" > build/m3_lir.pir
        "$PIRC" --verify-lir --caps="$prof" build/m3_lir.pir

        set +e
        "$PIRC" --interp --caps="$prof" "$f" > /dev/null 2>"$TMP_ERR"
        rc=$?
        set -e
        if [ "$rc" -ne "$exp" ]; then
            echo "FAIL: $f (--caps=$prof) exited with $rc (expected $exp)"
            cat "$TMP_ERR"
            exit 1
        fi
    done
done

echo "[M3 gate] Checking semantic text round-trip for f32 data items (Issue 01)..."
F32_SRC="tests/hir_exec/audit_f32_data_roundtrip.pir"
for mode in --print --emit-lir; do
    for opt in -O0 -O2; do
        "$PIRC" "$mode" "$opt" "$F32_SRC" > build/m3_lir.pir
        set +e
        "$PIRC" --interp "$opt" build/m3_lir.pir > /dev/null 2>"$TMP_ERR"
        rc=$?
        set -e
        if [ "$rc" -ne 42 ]; then
            echo "FAIL: $F32_SRC semantic round-trip ($mode $opt) exited $rc (expected 42)"
            cat "$TMP_ERR"
            exit 1
        fi
    done
done

echo "[M3 gate] Checking --use-external-as honors TMPDIR (Issue 10)..."
EXT_TMP="$(mktemp -d "${TMPDIR:-/tmp}/pirc_ext_as.XXXXXX")"
if ! TMPDIR="$EXT_TMP" "$PIRC" --use-external-as -c tests/interp_exec/01_ret_const.pir -o "$EXT_TMP/out.o" 2>"$TMP_ERR"; then
    echo "FAIL: --use-external-as failed with custom TMPDIR=$EXT_TMP"
    cat "$TMP_ERR"
    rm -rf "$EXT_TMP"
    exit 1
fi
if [ ! -s "$EXT_TMP/out.o" ]; then
    echo "FAIL: --use-external-as produced empty object file"
    rm -rf "$EXT_TMP"
    exit 1
fi
rm -rf "$EXT_TMP"

echo "ALL M3 LOWERING TESTS PASSED"
