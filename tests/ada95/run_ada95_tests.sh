#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Ada 95 -> ASIS 2.0 -> PIR Conformance & Differential Test Runner

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TDIR="$ROOT/tests/ada95"
ADA95_CC="$ROOT/frontends/ada95-pir/ada95-pir"
PIRC="${PIRC:-$ROOT/build/pirc}"
WITH_GNAT="${WITH_GNAT:-1}"
SDK_PATH="$(xcrun --show-sdk-path 2>/dev/null || echo /Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk)"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/ada95_tests.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

run_case() {
    local name="$1"
    shift
    local srcs=("$@")

    local ref_out=""
    if [ "$WITH_GNAT" = "1" ] && command -v gnatmake >/dev/null 2>&1; then
        local gdir="$TMP/gnat_${name}"
        mkdir -p "$gdir"
        local last_src=""
        for s in "${srcs[@]}"; do
            local b="$(basename "$s")"
            if [[ "$b" == *.ada ]]; then
                local unit
                unit="$(awk '/^procedure / {print tolower($2); exit}' "$s")"
                cp "$s" "$gdir/${unit}.adb"
                last_src="${unit}.adb"
            else
                cp "$s" "$gdir/$b"
                last_src="$b"
            fi
        done
        if ! (cd "$gdir" && gnatmake -q -gnat95 -O2 "$last_src" -o "$gdir/gnat_bin" -largs -B/usr/bin -Wl,-syslibroot,"$SDK_PATH") 2>"$TMP/gnat.err"; then
            echo "FAIL [$name] GNAT -gnat95 reference compile error:"
            cat "$TMP/gnat.err"
            FAIL=$((FAIL + 1))
            return
        fi
        "$gdir/gnat_bin" >"$TMP/${name}_gnat.out"
        ref_out="$TMP/${name}_gnat.out"
    fi

    local case_ok=1
    for cfg in "aarch64-apple-darwin:-O0" "aarch64-apple-darwin:-O2" "x86_64-apple-darwin:-O2"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        if ! "$ADA95_CC" --pirc="$PIRC" --target="$tgt" "$opt" "${srcs[@]}" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            case_ok=0
            continue
        fi
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        if [ "$tgt" = "x86_64-apple-darwin" ]; then
            if ! arch -x86_64 "$bin" >"$out" 2>"$TMP/run.err"; then
                echo "FAIL [$name $tgt $opt] runtime crash:"
                cat "$TMP/run.err"
                FAIL=$((FAIL + 1))
                case_ok=0
                continue
            fi
        else
            if ! "$bin" >"$out" 2>"$TMP/run.err"; then
                echo "FAIL [$name $tgt $opt] runtime crash:"
                cat "$TMP/run.err"
                FAIL=$((FAIL + 1))
                case_ok=0
                continue
            fi
        fi

        if [ -z "$ref_out" ]; then
            ref_out="$out"
            PASS=$((PASS + 1))
        elif ! cmp -s "$ref_out" "$out"; then
            echo "FAIL [$name $tgt $opt] output mismatch vs reference!"
            diff -u "$ref_out" "$out" || true
            FAIL=$((FAIL + 1))
            case_ok=0
        else
            PASS=$((PASS + 1))
        fi
    done
    if [ "$case_ok" -eq 1 ]; then
        echo "  PASS $name"
    fi
}

run_iso_case() {
    local name="$1"
    shift
    local srcs=("$@")
    local case_ok=1
    for cfg in "aarch64-apple-darwin:-O0" "aarch64-apple-darwin:-O2" "x86_64-apple-darwin:-O2"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        if ! "$ADA95_CC" --pirc="$PIRC" --target="$tgt" "$opt" "${srcs[@]}" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            case_ok=0
            continue
        fi
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        if [ "$tgt" = "x86_64-apple-darwin" ]; then
            if ! arch -x86_64 "$bin" >"$out" 2>"$TMP/run.err"; then
                echo "FAIL [$name $tgt $opt] runtime failure:"
                cat "$TMP/run.err"
                FAIL=$((FAIL + 1))
                case_ok=0
                continue
            fi
        else
            if ! "$bin" >"$out" 2>"$TMP/run.err"; then
                echo "FAIL [$name $tgt $opt] runtime failure:"
                cat "$TMP/run.err"
                FAIL=$((FAIL + 1))
                case_ok=0
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
    if [ "$case_ok" -eq 1 ]; then
        echo "  PASS iso:$name"
    fi
}

run_neg_case() {
    local name="$1"
    local src="$2"
    local err="$TMP/neg_${name}.err"
    local rc=0
    "$ADA95_CC" --check-only "$src" >"$err" 2>&1 || rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "FAIL [neg:$name] unexpectedly passed semantic check!"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$rc" -ge 128 ] || grep -qi "internal error\|unhandled exception\|PROGRAM_ERROR\|CONSTRAINT_ERROR\|ASSERTION_ERROR" "$err"; then
        echo "FAIL [neg:$name] compiler ICE/crash (rc=$rc):"
        cat "$err"
        FAIL=$((FAIL + 1))
        return
    fi
    PASS=$((PASS + 1))
    echo "  PASS neg:$name"
}

run_neg_multi_case() {
    local name="$1"
    shift
    local srcs=("$@")
    local err="$TMP/neg_multi_${name}.err"
    local rc=0
    "$ADA95_CC" --check-only "${srcs[@]}" >"$err" 2>&1 || rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "FAIL [neg_multi:$name] unexpectedly passed semantic check!"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$rc" -ge 128 ] || grep -qi "internal error\|unhandled exception\|PROGRAM_ERROR\|CONSTRAINT_ERROR\|ASSERTION_ERROR" "$err"; then
        echo "FAIL [neg_multi:$name] compiler ICE/crash (rc=$rc):"
        cat "$err"
        FAIL=$((FAIL + 1))
        return
    fi
    PASS=$((PASS + 1))
    echo "  PASS neg_multi:$name"
}

echo "=== [1/4] ASIS 2.0 API Conformance Test ==="
HOST_RT_SFX="arm64"
[ "$(uname -m)" != "arm64" ] && HOST_RT_SFX="x64"
if gprbuild -q -p -P "$TDIR/test_asis.gpr" -largs \
     "$ROOT/frontends/ada95-pir/build/pir_os_${HOST_RT_SFX}.o" \
     "$ROOT/frontends/ada95-pir/build/pir_rt_${HOST_RT_SFX}.o" \
     -B/usr/bin -Wl,-syslibroot,"$SDK_PATH" && \
   "$ROOT/frontends/ada95-pir/bin/test_asis"; then
    PASS=$((PASS + 1))
else
    echo "FAIL [test_asis] ASIS 2.0 conformance test failed!"
    FAIL=$((FAIL + 1))
fi

echo "=== [2/4] Ada 95 Single-File Execution & GNAT Differential Tests ==="
for f in "$TDIR"/[0-9]*.ada; do
    base="$(basename "$f" .ada)"
    run_case "$base" "$f"
done

echo "=== [3/4] Ada 95 Multi-Unit Child Package, Use Type & Controlled Tests ==="
run_case "multi_child" \
    "$TDIR/multi/geometry.ads" \
    "$TDIR/multi/geometry.adb" \
    "$TDIR/multi/geometry-scaled.ads" \
    "$TDIR/multi/geometry-scaled.adb" \
    "$TDIR/multi/multi_child_main.adb"

run_case "multi_controlled" \
    "$TDIR/multi/tracked_ctrl.ads" \
    "$TDIR/multi/tracked_ctrl.adb" \
    "$TDIR/multi/multi_controlled_main.adb"

run_case "multi_subunit" \
    "$TDIR/multi/calc.ads" \
    "$TDIR/multi/calc.adb" \
    "$TDIR/multi/calc-double.adb" \
    "$TDIR/multi/multi_subunit_main.adb"

run_case "multi_ch10_conformance" \
    "$TDIR/multi/reg_base.ads" \
    "$TDIR/multi/reg_base.adb" \
    "$TDIR/multi/reg_base-pub.ads" \
    "$TDIR/multi/reg_base-pub.adb" \
    "$TDIR/multi/reg_base-gchild.ads" \
    "$TDIR/multi/reg_base-gchild.adb" \
    "$TDIR/multi/reg_ichild.ads" \
    "$TDIR/multi/reg_helper.adb" \
    "$TDIR/multi/reg_elab_a.ads" \
    "$TDIR/multi/reg_elab_a.adb" \
    "$TDIR/multi/reg_elab_b.ads" \
    "$TDIR/multi/reg_elab_b.adb" \
    "$TDIR/multi/reg_gbox.ads" \
    "$TDIR/multi/reg_gbox.adb" \
    "$TDIR/multi/reg_ibox.ads" \
    "$TDIR/multi/reg_sub_p.ads" \
    "$TDIR/multi/reg_sub_p.adb" \
    "$TDIR/multi/reg_sub_p-inner.adb" \
    "$TDIR/multi/reg_sub_p-cnt.adb" \
    "$TDIR/multi/reg_conc_pkg.ads" \
    "$TDIR/multi/reg_conc_pkg.adb" \
    "$TDIR/multi/multi_ch10_main.adb"

run_case "multi_ctrl_deep" \
    "$TDIR/multi/reg_ctrl.ads" \
    "$TDIR/multi/reg_ctrl.adb" \
    "$TDIR/multi/multi_ctrl_deep_main.adb"

run_case "multi_streams" \
    "$TDIR/multi/reg_stream.ads" \
    "$TDIR/multi/reg_stream.adb" \
    "$TDIR/multi/multi_streams_main.adb"

run_case "multi_acats_ops" \
    "$TDIR/multi/reg_acats_ops.ads" \
    "$TDIR/multi/reg_acats_ops.adb" \
    "$TDIR/multi/multi_acats_main.adb"

run_case "multi_w1_ctrl" \
    "$TDIR/multi/w1_ctrl.ads" \
    "$TDIR/multi/w1_ctrl.adb" \
    "$TDIR/multi/multi_w1_ctrl_main.adb"

run_case "multi_w2_cw_rbr" \
    "$TDIR/multi/w2_rbr_root.ads" \
    "$TDIR/multi/w2_rbr_root.adb" \
    "$TDIR/multi/w2_rbr_ext.ads" \
    "$TDIR/multi/w2_rbr_ext.adb" \
    "$TDIR/multi/w2_rbr_gproc.ads" \
    "$TDIR/multi/w2_rbr_gproc.adb" \
    "$TDIR/multi/w2_rbr_inst.ads" \
    "$TDIR/multi/multi_w2_cw_rbr_main.adb"

run_iso_case "strict_iso_w1" "$TDIR/strict_iso_w1.ada"
run_iso_case "strict_iso_w2" "$TDIR/strict_iso_w2.ada"
run_iso_case "support_lib_test" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers.ads" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers.adb" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-vectors.ads" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-vectors.adb" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-hashed_maps.ads" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-hashed_maps.adb" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-hashed_sets.ads" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-hashed_sets.adb" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-string_maps.ads" \
    "$ROOT/frontends/ada95-pir/src/support/a95_containers-string_maps.adb" \
    "$ROOT/frontends/ada95-pir/src/support/a95_os.ads" \
    "$ROOT/frontends/ada95-pir/src/support/a95_os.adb" \
    "$TDIR/support_lib_test.adb"

echo "=== [4/4] Ada 95 Negative Legality Tests ==="
for f in "$TDIR"/neg/*.ada; do
    base="$(basename "$f" .ada)"
    run_neg_case "$base" "$f"
done

run_neg_multi_case "circular_with" \
    "$TDIR/multi/neg_multi/circ_a.ads" \
    "$TDIR/multi/neg_multi/circ_b.ads"

run_neg_multi_case "pub_child_with_priv_sib" \
    "$TDIR/multi/neg_multi/priv_parent.ads" \
    "$TDIR/multi/neg_multi/priv_parent-secret.ads" \
    "$TDIR/multi/neg_multi/priv_parent-bad_proc.adb"

run_neg_multi_case "pure_with_impure" \
    "$TDIR/multi/neg_multi/impure_pkg.ads" \
    "$TDIR/multi/neg_multi/bad_pure.ads"

echo "========================================="
echo "Ada 95 Tests: PASS=$PASS  FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
