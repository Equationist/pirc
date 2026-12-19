#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Secondary Ada 83 Benchmark Suite Runner:
#   Compares ada-pir/pirc against GNAT (GCC Ada) on realistic Ada 83 workloads:
#     01_booch_containers, 02_avionics_ekf, 03_telemetry_crc_lz, 04_dense_lu_chol,
#     05_atc_radar_track, 06_arinc429_sched, 07_sparse_fem_cg

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
ADA_CC="${ADA_CC:-$ROOT/frontends/ada-pir/ada-pir}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
OPT="${OPT:--O3}"
BENCHES="${BENCHES:-all}"
GNAT_LARGS="$(pir_gnat_largs)"

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/secondary_ada83_${OPT#-}.tsv}"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sec_ada.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

STATS_REPORT="$TMP/stats_report"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/lib/stats_report.c" -o "$STATS_REPORT" -lm

GNATMAKE="$(pir_find_tool gnatmake || true)"
if [ "${GNAT:-}" = "none" ]; then GNATMAKE=""; fi

echo "=== Secondary Ada 83 Benchmark Suite (target=${TARGET}, opt=${OPT}) ==="
echo "  pirc: $("$PIRC" --version)"
echo "  gnat: ${GNATMAKE:-none}"
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

get_text_size() { size "$1" 2>/dev/null | awk 'NR==2{print $1}' || echo 0; }

for src in "$SCRIPT_DIR"/[0-9][0-9]_*.adb; do
    base="$(basename "$src" .adb)"
    want_bench "$base" || continue
    ref_chk=""

    # 1. ada-pir + pirc
    pbin="$TMP/${base}_pirc"
    if PIRC="$PIRC" "$ADA_CC" --target="$TARGET" "$OPT" "$src" -o "$pbin" 2>"$TMP/err.txt"; then
        sz="$(get_text_size "$pbin")"
        set +e
        out="$("$pbin" 2>"$TMP/rerr.txt")"
        rc=$?
        set -e
        if [ "$rc" -ne 0 ]; then
            echo "  [$base/pirc] RUN FAIL (rc=$rc):"
            cat "$TMP/rerr.txt" | head -n 5 | sed 's/^/    /'
            printf "%s\tpirc\t0\t0\t%s\t\tRUN_FAIL\n" "$base" "$sz" >> "$OUT_TSV"
            continue
        fi
        med="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MEDIAN_MS=/){sub(/^MEDIAN_MS=/,"",$i); print $i}}')"
        min="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MIN_MS=/){sub(/^MIN_MS=/,"",$i); print $i}}')"
        chk="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^CHK=/){sub(/^CHK=/,"",$i); print $i}}')"
        ref_chk="$chk"
        printf "  %-22s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [OK]\n" \
            "$base" "pirc" "$med" "$min" "$sz" "$chk"
        printf "%s\tpirc\t%s\t%s\t%s\t%s\tOK\n" "$base" "$med" "$min" "$sz" "$chk" >> "$OUT_TSV"
    else
        echo "  [$base/pirc] BUILD FAIL:"
        head -n 8 "$TMP/err.txt" | sed 's/^/    /'
        printf "%s\tpirc\t0\t0\t0\t\tBUILD_FAIL\n" "$base" >> "$OUT_TSV"
    fi

    # 2. GNAT (GCC Ada)
    if [ -n "$GNATMAKE" ]; then
        gdir="$TMP/gnat_${base}"
        mkdir -p "$gdir"
        cp "$src" "$gdir/$base.adb"
        gbin="$gdir/$base"
        # shellcheck disable=SC2086
        if (cd "$gdir" && "$GNATMAKE" -q -gnat83 -gnatq "$OPT" "$base.adb" -o "$gbin" -largs $GNAT_LARGS) 2>"$TMP/gerr.txt"; then
            sz="$(get_text_size "$gbin")"
            set +e
            out="$("$gbin" 2>"$TMP/rerr.txt")"
            rc=$?
            set -e
            if [ "$rc" -ne 0 ]; then
                echo "  [$base/gnat] RUN FAIL (rc=$rc):"
                cat "$TMP/rerr.txt" | head -n 5 | sed 's/^/    /'
                printf "%s\tgnat\t0\t0\t%s\t\tRUN_FAIL\n" "$base" "$sz" >> "$OUT_TSV"
                continue
            fi
            med="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MEDIAN_MS=/){sub(/^MEDIAN_MS=/,"",$i); print $i}}')"
            min="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MIN_MS=/){sub(/^MIN_MS=/,"",$i); print $i}}')"
            chk="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^CHK=/){sub(/^CHK=/,"",$i); print $i}}')"
            st="OK"
            if [ -n "$ref_chk" ] && [ "$chk" != "$ref_chk" ]; then st="CHK_MISMATCH"; fi
            printf "  %-22s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
                "$base" "gnat" "$med" "$min" "$sz" "$chk" "$st"
            printf "%s\tgnat\t%s\t%s\t%s\t%s\t%s\n" "$base" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
        else
            echo "  [$base/gnat] BUILD FAIL:"
            head -n 8 "$TMP/gerr.txt" | sed 's/^/    /'
            printf "%s\tgnat\t0\t0\t0\t\tBUILD_FAIL\n" "$base" >> "$OUT_TSV"
        fi
    fi
done

BASE_ADA="${GNATMAKE:+gnat}"
[ -z "$BASE_ADA" ] && BASE_ADA="pirc"
"$STATS_REPORT" mainframe "$OUT_TSV" "$BASE_ADA"
echo ""
echo "Results written to: $OUT_TSV"
