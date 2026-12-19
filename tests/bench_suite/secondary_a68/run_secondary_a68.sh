#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Secondary Algol 68RS Benchmark Suite Runner:
#   Benchmarks a68-pir/pirc (-O2 and -O3) and compares against GCC ga68 when available:
#     01_nag_lu_cheb, 02_compl_fft, 03_adaptive_quad, 04_ella_sim,
#     05_rk4_nbody_ode, 06_sym_diff_eval, 07_sor_pde_2d

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
A68_DIR="$ROOT/frontends/a68-pir"
A68_PIR="${A68_PIR:-$A68_DIR/bin/a68-pir}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
OPT="${OPT:--O3}"
BENCHES="${BENCHES:-all}"

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

STD_DIR="$A68_DIR/build/stdlib/$TARGET"
STD_LIB="$STD_DIR/liba68stdlib.a"
RT_LIB="$A68_DIR/build/runtime/$TARGET/liba68rt.a"

GA68="$(pir_find_tool /opt/homebrew/bin/ga68-16 /opt/homebrew/bin/ga68 "$HOME/.local/opt/gcc16-a68/bin/ga68-16" ga68-16 ga68 || true)"
if [ "${GA68_OFF:-}" = "1" ]; then GA68=""; fi

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/secondary_a68.tsv}"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sec_a68.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

echo "=== Secondary Algol 68RS Benchmark Suite (target=${TARGET}, opt=${OPT}) ==="
echo "  pirc: $("$PIRC" --version)"
echo "  ga68: ${GA68:-not installed (comparing a68-pir -O0 vs -O2 vs -O3)}"
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

get_text_size() { size "$1" 2>/dev/null | awk 'NR==2{print $1}' || echo 0; }

time_binary() {
    python3 - "$1" <<'PY'
import subprocess, sys, time
bin_path = sys.argv[1]
r = subprocess.run([bin_path], capture_output=True, text=True, check=True)
chk = ""
for tok in r.stdout.split():
    if tok.startswith("CHK="):
        chk = tok.split("=", 1)[1]
times = []
for _ in range(5):
    t0 = time.perf_counter_ns()
    subprocess.run([bin_path], capture_output=True, text=True, check=True)
    t1 = time.perf_counter_ns()
    times.append((t1 - t0) / 1e6)
times.sort()
print(f"{times[len(times)//2]:.3f} {times[0]:.3f} {chk}")
PY
}

# Convert Algol 68RS PROGRAM ... CONTEXT VOID USE standard ... FINISH to RR Algol 68 for ga68
make_rr_wrapper() {
    local in_src="$1"
    local out_src="$2"
    {
        echo "BEGIN"
        echo "    PROC print_str = (STRING s) VOID: puts(s);"
        echo "    PROC print_int = (INT v) VOID: puts(whole(v, 0));"
        echo "    PROC newline   = VOID: puts(\"'n\");"
        sed -e '1s/^PROGRAM .*$/BEGIN/' -e '$s/^FINISH$/END/' "$in_src"
        echo "END"
    } > "$out_src"
}

for src in "$SCRIPT_DIR"/[0-9][0-9]_*.a68; do
    base="$(basename "$src" .a68)"
    want_bench "$base" || continue
    ref_chk=""

    if ! "$A68_PIR" --target="$TARGET" -I "$STD_DIR" -o "$TMP/${base}.pir" "$src" 2>"$TMP/err.txt"; then
        echo "  [$base/a68-pir] FRONTEND FAIL:"
        head -n 8 "$TMP/err.txt" | sed 's/^/    /'
        printf "%s\tpirc_O2\t0\t0\t0\t\tBUILD_FAIL\n" "$base" >> "$OUT_TSV"
        continue
    fi

    for opt_lbl in "pirc_O0:-O0" "pirc_O2:-O2" "pirc_O3:-O3"; do
        IFS=: read -r lbl oflag <<< "$opt_lbl"
        pbin="$TMP/${base}_${lbl}"
        if "$PIRC" --target="$TARGET" "$oflag" -c "$TMP/${base}.pir" -o "$TMP/${base}_${lbl}.o" 2>"$TMP/err.txt" && \
           cc "$TMP/${base}_${lbl}.o" "$STD_LIB" "$RT_LIB" -lm -lpthread -o "$pbin" 2>"$TMP/err.txt"; then
            sz="$(get_text_size "$pbin")"
            read -r med min chk <<< "$(time_binary "$pbin")"
            st="OK"
            if [ -z "$ref_chk" ]; then ref_chk="$chk"; elif [ "$chk" != "$ref_chk" ]; then st="CHK_MISMATCH"; fi
            printf "  %-20s %-8s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
                "$base" "$lbl" "$med" "$min" "$sz" "$chk" "$st"
            printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n" "$base" "$lbl" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
        else
            echo "  [$base/$lbl] BUILD FAIL:"
            head -n 8 "$TMP/err.txt" | sed 's/^/    /'
            printf "%s\t%s\t0\t0\t0\t\tBUILD_FAIL\n" "$base" "$lbl" >> "$OUT_TSV"
        fi
    done

    if [ -n "$GA68" ]; then
        make_rr_wrapper "$src" "$TMP/${base}_rr.a68"
        gbin="$TMP/${base}_ga68"
        if "$GA68" -fstropping=upper "$OPT" "$TMP/${base}_rr.a68" -o "$gbin" 2>"$TMP/gerr.txt"; then
            sz="$(get_text_size "$gbin")"
            read -r med min chk <<< "$(time_binary "$gbin")"
            st="OK"
            if [ -n "$ref_chk" ] && [ "$chk" != "$ref_chk" ]; then st="CHK_MISMATCH"; fi
            printf "  %-20s %-8s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
                "$base" "ga68" "$med" "$min" "$sz" "$chk" "$st"
            printf "%s\tga68\t%s\t%s\t%s\t%s\t%s\n" "$base" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
        else
            echo "  [$base/ga68] BUILD FAIL (dialect wrapper)"
            printf "%s\tga68\t0\t0\t0\t\tBUILD_FAIL\n" "$base" >> "$OUT_TSV"
        fi
    fi
done

BASE_A68="${GA68:+ga68}"
[ -z "$BASE_A68" ] && BASE_A68="pirc_O0"
python3 "$SUITE_DIR/lib/stats_report.py" mainframe "$OUT_TSV" "$BASE_A68"
echo ""
echo "Results written to: $OUT_TSV"
