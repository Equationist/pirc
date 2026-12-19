#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Secondary Modula-2 (PIM4) Benchmark Suite Runner:
#   Compares m2-pir/pirc against GNU Modula-2 (gm2 -fpim4) on realistic PIM4 workloads:
#     01_compiler_front, 02_bitset_dataflow, 03_lzw_codec, 04_numlib_fft_lu,
#     05_btree_index, 06_dijkstra_mst, 07_lilith_raster

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
M2_DIR="$ROOT/frontends/m2-pir"
M2_PIR="${M2_PIR:-$M2_DIR/bin/m2-pir}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
OPT="${OPT:--O3}"
BENCHES="${BENCHES:-all}"

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

STD_SBM="$M2_DIR/build/stdlib/$TARGET/sbm"
STD_LIB="$M2_DIR/build/stdlib/$TARGET/libm2stdlib.a"

GM2=""
if [ "${GM2_OFF:-}" != "1" ]; then
    for cand in /opt/homebrew/bin/gm2-16 /opt/homebrew/bin/gm2 \
                "$HOME/.local/opt/gcc16-m2/bin/gm2-16" "$HOME/.local/opt/gcc16-lang/bin/gm2-16" \
                /usr/local/bin/gm2 gm2; do
        if command -v "$cand" >/dev/null 2>&1; then
            GM2="$(command -v "$cand")"
            # Prefer native host-arch gm2 over Rosetta x86_64 gm2 on Apple Silicon
            if [ "$PIR_HOST_OS" = "Darwin" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
                if file -L "$GM2" 2>/dev/null | grep -q "arm64"; then
                    break
                fi
            else
                break
            fi
        fi
    done
fi

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/secondary_m2_${OPT#-}.tsv}"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sec_m2.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

echo "=== Secondary Modula-2 (PIM4) Benchmark Suite (target=${TARGET}, opt=${OPT}) ==="
echo "  pirc: $("$PIRC" --version)"
echo "  gm2 : ${GM2:-none}"
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

get_text_size() { size "$1" 2>/dev/null | awk 'NR==2{print $1}' || echo 0; }

time_binary() {
    python3 - "$1" <<'PY'
import subprocess, sys, time
bin_path = sys.argv[1]
# Warmup
r = subprocess.run([bin_path], capture_output=True, text=True, check=True)
chk = ""
for tok in r.stdout.split():
    if tok.startswith("CHK="):
        chk = tok.split("=", 1)[1]
times = []
for _ in range(5):
    t0 = time.perf_counter_ns()
    r2 = subprocess.run([bin_path], capture_output=True, text=True, check=True)
    t1 = time.perf_counter_ns()
    times.append((t1 - t0) / 1e6)
times.sort()
print(f"{times[len(times)//2]:.3f} {times[0]:.3f} {chk}")
PY
}

for src in "$SCRIPT_DIR"/[0-9][0-9]_*.mod; do
    base="$(basename "$src" .mod)"
    want_bench "$base" || continue
    ref_chk=""

    # 1. m2-pir + pirc
    pbin="$TMP/${base}_pirc"
    if "$M2_PIR" -I "$STD_SBM" -o "$TMP/${base}.pir" "$src" 2>"$TMP/err.txt" && \
       "$PIRC" --target="$TARGET" "$OPT" -c "$TMP/${base}.pir" -o "$TMP/${base}.o" 2>"$TMP/err.txt" && \
       cc "$TMP/${base}.o" "$STD_LIB" -lm -lpthread -o "$pbin" 2>"$TMP/err.txt"; then
        sz="$(get_text_size "$pbin")"
        read -r med min chk <<< "$(time_binary "$pbin")"
        ref_chk="$chk"
        printf "  %-22s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [OK]\n" \
            "$base" "pirc" "$med" "$min" "$sz" "$chk"
        printf "%s\tpirc\t%s\t%s\t%s\t%s\tOK\n" "$base" "$med" "$min" "$sz" "$chk" >> "$OUT_TSV"
    else
        echo "  [$base/pirc] BUILD FAIL:"
        head -n 8 "$TMP/err.txt" | sed 's/^/    /'
        printf "%s\tpirc\t0\t0\t0\t\tBUILD_FAIL\n" "$base" >> "$OUT_TSV"
    fi

    # 2. gm2 (GNU Modula-2)
    if [ -n "$GM2" ]; then
        gbin="$TMP/${base}_gm2"
        if "$GM2" -fpim4 "$OPT" "$src" -o "$gbin" 2>"$TMP/gerr.txt"; then
            sz="$(get_text_size "$gbin")"
            read -r med min chk <<< "$(time_binary "$gbin")"
            st="OK"
            if [ -n "$ref_chk" ] && [ "$chk" != "$ref_chk" ]; then st="CHK_MISMATCH"; fi
            printf "  %-22s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
                "$base" "gm2" "$med" "$min" "$sz" "$chk" "$st"
            printf "%s\tgm2\t%s\t%s\t%s\t%s\t%s\n" "$base" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
        else
            echo "  [$base/gm2] BUILD FAIL:"
            head -n 8 "$TMP/gerr.txt" | sed 's/^/    /'
            printf "%s\tgm2\t0\t0\t0\t\tBUILD_FAIL\n" "$base" >> "$OUT_TSV"
        fi
    fi
done

BASE_M2="${GM2:+gm2}"
[ -z "$BASE_M2" ] && BASE_M2="pirc"
python3 "$SUITE_DIR/lib/stats_report.py" mainframe "$OUT_TSV" "$BASE_M2"
echo ""
echo "Results written to: $OUT_TSV"
