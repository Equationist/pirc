#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_m5.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

if [ -n "${PIRC_TEST_JOBS:-}" ]; then
    JOBS="$PIRC_TEST_JOBS"
elif command -v sysctl >/dev/null 2>&1 && sysctl -n hw.ncpu >/dev/null 2>&1; then
    JOBS="$(sysctl -n hw.ncpu)"
elif command -v nproc >/dev/null 2>&1; then
    JOBS="$(nproc)"
else
    JOBS=4
fi
case "$JOBS" in
    ''|*[!0-9]*|0) JOBS=1 ;;
esac

check_pattern() {
    haystack="$1"
    pat="$2"
    if printf '%s' "$pat" | grep -Eq '^[A-Za-z0-9_]+$'; then
        grep -Eq "(^|[^A-Za-z0-9_.])${pat}([^A-Za-z0-9_]|$)" "$haystack"
    else
        grep -Fq -- "$pat" "$haystack"
    fi
}

run_opt_fixture() {
    f="$1"
    jdir="$2"
    mkdir -p "$jdir"
    {
        opt_level="$(sed -n 's|^; OPT_LEVEL: ||p' "$f" | head -n 1)"
        if [ -z "$opt_level" ]; then opt_level="-O2"; fi
        exp_ret="$(sed -n 's|^; EXPECT_RET: ||p' "$f" | head -n 1)"
        no_crit="$(sed -n 's|^; EXPECT_NO_CRITICAL_EDGES: ||p' "$f" | head -n 1)"

        lir_out="$jdir/out.lir"
        if ! "$BIN" --emit-lir "$opt_level" "$f" >"$lir_out" 2>"$jdir/err.txt"; then
            echo "FAIL: --emit-lir $opt_level failed on $f:"
            cat "$jdir/err.txt"
            echo "0 1" >"$jdir/res"
            return 0
        fi

        if ! "$BIN" --verify-lir "$lir_out" >/dev/null 2>"$jdir/err.txt"; then
            echo "FAIL: emitted LIR failed --verify-lir on $f:"
            cat "$jdir/err.txt"
            echo "0 1" >"$jdir/res"
            return 0
        fi

        ok=1

        sed -n 's|^; EXPECT_LIR_CONTAINS: ||p' "$f" >"$jdir/contains.txt"
        while IFS= read -r pat; do
            [ -z "$pat" ] && continue
            if ! check_pattern "$lir_out" "$pat"; then
                echo "FAIL: $f missing expected LIR pattern: [$pat]"
                ok=0
            fi
        done <"$jdir/contains.txt"

        sed -n 's|^; EXPECT_LIR_FORBIDS: ||p' "$f" >"$jdir/forbids.txt"
        while IFS= read -r pat; do
            [ -z "$pat" ] && continue
            if check_pattern "$lir_out" "$pat"; then
                echo "FAIL: $f contains forbidden LIR pattern: [$pat]"
                ok=0
            fi
        done <"$jdir/forbids.txt"

        sed -n 's|^; EXPECT_HOIST_BEFORE: ||p' "$f" >"$jdir/hoist.txt"
        while IFS= read -r spec; do
            [ -z "$spec" ] && continue
            lbl="$(printf '%s' "$spec" | awk '{print $1}')"
            op="$(printf '%s' "$spec" | awk '{print $2}')"
            if ! awk -v lbl="$lbl" -v op="$op" '
                BEGIN { op_line = 0; lbl_line = 0 }
                $0 ~ ("^" lbl "([[:space:]]*\\([^)]*\\))?:") { if (lbl_line == 0) lbl_line = NR }
                index($0, op) > 0 { if (op_line == 0) op_line = NR }
                END { exit !(op_line > 0 && lbl_line > 0 && op_line < lbl_line) }
            ' "$lir_out"; then
                echo "FAIL: $f did not hoist [$op] before [$lbl]"
                ok=0
            fi
        done <"$jdir/hoist.txt"

        sed -n 's|^; EXPECT_IN_LOOP: ||p' "$f" >"$jdir/inloop.txt"
        while IFS= read -r op; do
            [ -z "$op" ] && continue
            if ! awk -v op="$op" '
                BEGIN { in_loop = 0; found = 0 }
                /^(loop|body)([[:space:]]*\([^)]*\))?:/ { in_loop = 1 }
                /^exit([[:space:]]*\([^)]*\))?:/ || /^\.endproc/ { in_loop = 0 }
                in_loop && index($0, op) > 0 { found = 1 }
                END { exit !found }
            ' "$lir_out"; then
                echo "FAIL: $f expected [$op] to remain inside loop"
                ok=0
            fi
        done <"$jdir/inloop.txt"

        if [ "$no_crit" = "true" ]; then
            if ! awk '
                function add_edge(a, b) {
                    if (a == "" || b == "") return;
                    ne++;
                    edge_from[ne] = a;
                    edge_to[ne] = b;
                    succs[a]++;
                    preds[b]++;
                }
                function check_fn() {
                    for (e in edge_from) {
                        a = edge_from[e]; b = edge_to[e];
                        if (succs[a] > 1 && preds[b] > 1) {
                            printf("critical edge %s -> %s (succs=%d preds=%d)\n", a, b, succs[a], preds[b]) > "/dev/stderr";
                            bad = 1;
                        }
                    }
                    delete succs; delete preds; delete edge_from; delete edge_to; ne = 0;
                }
                BEGIN { cur = ""; ne = 0; bad = 0 }
                /^\.endproc/ { check_fn(); cur = ""; next }
                /^[A-Za-z_][A-Za-z0-9_]*([[:space:]]*\([^)]*\))?:/ {
                    lbl = $0;
                    sub(/[[:space:]]*(\([^)]*\))?:.*/, "", lbl);
                    cur = lbl;
                    next;
                }
                cur != "" && $1 == "jmp" {
                    rest = $0;
                    sub(/^[[:space:]]*jmp[[:space:]]+/, "", rest);
                    if (match(rest, /^[A-Za-z_][A-Za-z0-9_]*/)) {
                        add_edge(cur, substr(rest, RSTART, RLENGTH));
                    }
                    next;
                }
                cur != "" && $1 == "br" {
                    rest = $0;
                    sub(/^[[:space:]]*br[[:space:]]+[^,]+,[[:space:]]*/, "", rest);
                    if (match(rest, /^[A-Za-z_][A-Za-z0-9_]*/)) {
                        t1 = substr(rest, RSTART, RLENGTH);
                        add_edge(cur, t1);
                        rest = substr(rest, RSTART + RLENGTH);
                        sub(/^[[:space:]]*\([^)]*\)/, "", rest);
                        sub(/^[[:space:]]*,[[:space:]]*/, "", rest);
                        if (match(rest, /^[A-Za-z_][A-Za-z0-9_]*/)) {
                            add_edge(cur, substr(rest, RSTART, RLENGTH));
                        }
                    }
                    next;
                }
                cur != "" && $1 ~ /^switch\.i/ {
                    rest = $0;
                    sub(/^[[:space:]]*switch\.[^[:space:]]+[[:space:]]+[^,]+,[[:space:]]*/, "", rest);
                    if (match(rest, /^[A-Za-z_][A-Za-z0-9_]*/)) {
                        add_edge(cur, substr(rest, RSTART, RLENGTH));
                    }
                    next;
                }
                cur != "" && $1 == ".case" {
                    rest = $0;
                    sub(/^[[:space:]]*\.case[[:space:]]+[^,]+,[[:space:]]*/, "", rest);
                    if (match(rest, /^[A-Za-z_][A-Za-z0-9_]*/)) {
                        add_edge(cur, substr(rest, RSTART, RLENGTH));
                    }
                    next;
                }
                cur != "" && ($1 == ".range_s" || $1 == ".range_u") {
                    rest = $0;
                    sub(/^[[:space:]]*\.range_[su][[:space:]]+[^,]+,[[:space:]]*[^,]+,[[:space:]]*/, "", rest);
                    if (match(rest, /^[A-Za-z_][A-Za-z0-9_]*/)) {
                        add_edge(cur, substr(rest, RSTART, RLENGTH));
                    }
                    next;
                }
                END { exit bad }
            ' "$lir_out"; then
                echo "FAIL: $f still contains a critical edge"
                ok=0
            fi
        fi

        if [ -n "$exp_ret" ]; then
            for lvl in -O0 -O1 -O2; do
                set +e
                "$BIN" --interp "$lvl" "$f" >"$jdir/run.out" 2>"$jdir/run.err"
                rc=$?
                set -e
                if [ "$rc" -ne "$exp_ret" ]; then
                    echo "FAIL: $f ($lvl) returned $rc, expected $exp_ret"
                    cat "$jdir/run.err"
                    ok=0
                fi
            done
        fi

        if [ "$ok" -eq 1 ]; then
            echo "  OPT PASS $f"
            echo "1 0" >"$jdir/res"
        else
            echo "  --- emitted LIR for $f ---"
            cat "$lir_out"
            echo "0 1" >"$jdir/res"
        fi
    } >"$jdir/log" 2>&1
}

run_diff_test() {
    f="$1"
    jdir="$2"
    mkdir -p "$jdir"
    {
        set +e
        "$BIN" --interp -O0 "$f" >"$jdir/o0.out" 2>"$jdir/o0.err"
        rc0=$?
        "$BIN" --interp -O1 "$f" >"$jdir/o1.out" 2>"$jdir/o1.err"
        rc1=$?
        "$BIN" --interp -O2 "$f" >"$jdir/o2.out" 2>"$jdir/o2.err"
        rc2=$?
        set -e

        if [ "$rc0" -ne "$rc1" ] || [ "$rc0" -ne "$rc2" ] || \
           ! cmp -s "$jdir/o0.out" "$jdir/o1.out" || \
           ! cmp -s "$jdir/o0.out" "$jdir/o2.out"; then
            echo "FAIL: differential mismatch on $f (rc: O0=$rc0 O1=$rc1 O2=$rc2)"
            [ -s "$jdir/o1.err" ] && cat "$jdir/o1.err"
            [ -s "$jdir/o2.err" ] && cat "$jdir/o2.err"
            echo "0 1" >"$jdir/res"
        else
            echo "1 0" >"$jdir/res"
        fi
    } >"$jdir/log" 2>&1
}

collect_batch() {
    prefix="$1"
    start_i="$2"
    end_i="$3"
    i="$start_i"
    while [ "$i" -le "$end_i" ]; do
        jdir="$TMP_DIR/${prefix}_${i}"
        [ -s "$jdir/log" ] && cat "$jdir/log"
        if [ -r "$jdir/res" ]; then
            read -r p fl <"$jdir/res"
            PASS=$((PASS + p))
            FAIL=$((FAIL + fl))
        else
            echo "FAIL: internal test runner error (missing result for ${prefix}_${i})"
            FAIL=$((FAIL + 1))
        fi
        i=$((i + 1))
    done
}

echo "[M5 gate] Running optimizer fixture tests in tests/opt/*.pir (jobs=$JOBS)..."
idx=0
batch_start=1
running=0
for f in tests/opt/*.pir; do
    idx=$((idx + 1))
    if [ "$JOBS" -le 1 ]; then
        run_opt_fixture "$f" "$TMP_DIR/opt_$idx"
        collect_batch opt "$idx" "$idx"
    else
        run_opt_fixture "$f" "$TMP_DIR/opt_$idx" &
        running=$((running + 1))
        if [ "$running" -ge "$JOBS" ]; then
            wait
            collect_batch opt "$batch_start" "$idx"
            batch_start=$((idx + 1))
            running=0
        fi
    fi
done
if [ "$running" -gt 0 ]; then
    wait
    collect_batch opt "$batch_start" "$idx"
fi

echo "[M5 gate] Running differential -O0 vs -O1 vs -O2 execution tests (jobs=$JOBS)..."
idx=0
batch_start=1
running=0
for dir in tests/interp_exec tests/hir_exec tests/hir_m4_exec; do
    for f in "$dir"/*.pir; do
        idx=$((idx + 1))
        if [ "$JOBS" -le 1 ]; then
            run_diff_test "$f" "$TMP_DIR/diff_$idx"
            collect_batch diff "$idx" "$idx"
        else
            run_diff_test "$f" "$TMP_DIR/diff_$idx" &
            running=$((running + 1))
            if [ "$running" -ge "$JOBS" ]; then
                wait
                collect_batch diff "$batch_start" "$idx"
                batch_start=$((idx + 1))
                running=0
            fi
        fi
    done
done
if [ "$running" -gt 0 ]; then
    wait
    collect_batch diff "$batch_start" "$idx"
fi

echo "[M5 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
