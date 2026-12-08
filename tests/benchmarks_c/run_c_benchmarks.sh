#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BDIR="$ROOT/tests/benchmarks_c"
PIRC="${PIRC:-$ROOT/build/pirc}"
CC_PIR="${CC_PIR:-${SLIMCC:-$ROOT/frontends/cc-pir/cc-pir}}"
ARCH="${ARCH:-arm64}"
CLANG="${CLANG:-clang}"
if [ "$ARCH" = "x86_64" ] || [ "$ARCH" = "x64" ]; then
    ARCH="x86_64"
    TARGET_DESC="x86_64-apple-darwin (Rosetta 2)"
    CLANG_ARCH_FLAGS=(-arch x86_64)
    CC_PIR_ARCH_FLAGS=(-arch x86_64)
    GCC="${GCC:-/usr/local/bin/gcc-14}"
else
    TARGET_DESC="aarch64-apple-darwin"
    CLANG_ARCH_FLAGS=()
    CC_PIR_ARCH_FLAGS=()
    GCC="${GCC:-/opt/homebrew/bin/gcc-16}"
    if [ ! -x "$GCC" ]; then
        GCC="/opt/homebrew/Cellar/gcc/16.2.0/bin/gcc-16"
    fi
fi
ITERS="${ITERS:-15}"
MODE="${1:-all}"

TMPB="$(mktemp -d "${TMPDIR:-/tmp}/pirc_c_bench.XXXXXX")"
trap 'rm -rf "$TMPB"' EXIT

echo "=== Expanded C99 + SPECint-2017 + SPECfp-2017 Benchmark Suite (${TARGET_DESC}, ${ITERS} iters median) ==="
echo "  Clang:       $("$CLANG" --version | head -n 1)"
echo "  GCC:         $("$GCC" --version | head -n 1) ($("$GCC" -dumpmachine))"
echo "  cc-pir+pirc: $("$PIRC" --version)"
echo ""
printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | %s\n" \
    "Benchmark" "cl -O2" "cl -O3" "gcc -O2" "gcc -O3" "pir -O2" "pir -O3" \
    "O3/cl2" "O3/cl3" "O3/gc2" "O3/gc3" "Status"
echo "-----------------------------------------------------------------------------------------------------------------------------------------------------------"

# Accumulators for cc-pir -O2 and cc-pir -O3 across subsets
all2_cl2=0; all2_cl3=0; all2_gc2=0; all2_gc3=0
all3_cl2=0; all3_cl3=0; all3_gc2=0; all3_gc3=0; all_n=0
int2_cl2=0; int2_cl3=0; int2_gc2=0; int2_gc3=0
int3_cl2=0; int3_cl3=0; int3_gc2=0; int3_gc3=0; int_n=0
fp2_cl2=0;  fp2_cl3=0;  fp2_gc2=0;  fp2_gc3=0
fp3_cl2=0;  fp3_cl3=0;  fp3_gc2=0;  fp3_gc3=0;  fp_n=0
s172_cl2=0; s172_cl3=0; s172_gc2=0; s172_gc3=0
s173_cl2=0; s173_cl3=0; s173_gc2=0; s173_gc3=0; s17_n=0
sfp2_cl2=0; sfp2_cl3=0; sfp2_gc2=0; sfp2_gc3=0
sfp3_cl2=0; sfp3_cl3=0; sfp3_gc2=0; sfp3_gc3=0; sfp_n=0
spe2_cl2=0; spe2_cl3=0; spe2_gc2=0; spe2_gc3=0
spe3_cl2=0; spe3_cl3=0; spe3_gc2=0; spe3_gc3=0; spe_n=0
failed=0

add_log() {
    awk -v s="$1" -v r="$2" -v p="$3" 'BEGIN { printf "%.12f", s + log(r / p) }'
}

fmt_gm() {
    awk -v s="$1" -v n="$2" 'BEGIN { if (n <= 0) print "   N/A"; else printf "%6.1f%%", exp(s / n) * 100.0 }'
}

for f in "$BDIR"/[0-9][0-9]_*.c; do
    base="$(basename "$f" .c)"
    num="${base%%_*}"
    num_dec=$((10#$num))

    if [ "$MODE" = "--specint" ] && { [ "$num_dec" -lt 9 ] || [ "$num_dec" -gt 20 ]; }; then
        continue
    fi
    if [ "$MODE" = "--spec17" ] && { [ "$num_dec" -lt 9 ] || [ "$num_dec" -gt 18 ]; }; then
        continue
    fi
    if [ "$MODE" = "--specfp" ] && [ "$num_dec" -lt 21 ]; then
        continue
    fi
    if [ "$MODE" = "--fp" ] && [ "$num_dec" -ne 1 ] && [ "$num_dec" -ne 2 ] && [ "$num_dec" -ne 8 ] && [ "$num_dec" -lt 21 ]; then
        continue
    fi

    "$CLANG"  ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} -std=c99 -O2 -Wall -Wextra -Werror -I"$BDIR" "$f" -lm -o "$TMPB/${base}_cl2"
    "$CLANG"  ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} -std=c99 -O3 -Wall -Wextra -Werror -I"$BDIR" "$f" -lm -o "$TMPB/${base}_cl3"
    "$GCC"    -std=c99 -O2 -Wall -Wextra -Werror -I"$BDIR" "$f" -lm -o "$TMPB/${base}_gc2"
    "$GCC"    -std=c99 -O3 -Wall -Wextra -Werror -I"$BDIR" "$f" -lm -o "$TMPB/${base}_gc3"
    "$CC_PIR" ${CC_PIR_ARCH_FLAGS[@]+"${CC_PIR_ARCH_FLAGS[@]}"} --pirc="$PIRC" -O2 -I"$BDIR" "$f" -lm -o "$TMPB/${base}_pir2" 2>"$TMPB/err.txt" || { cat "$TMPB/err.txt" >&2; exit 1; }
    "$CC_PIR" ${CC_PIR_ARCH_FLAGS[@]+"${CC_PIR_ARCH_FLAGS[@]}"} --pirc="$PIRC" -O3 -I"$BDIR" "$f" -lm -o "$TMPB/${base}_pir3" 2>"$TMPB/err.txt" || { cat "$TMPB/err.txt" >&2; exit 1; }

    # Short warmup eliminates macOS first-exec / P-core ramp jitter
    "$TMPB/${base}_cl2" 2 >/dev/null
    "$TMPB/${base}_cl3" 2 >/dev/null
    "$TMPB/${base}_gc2" 2 >/dev/null
    "$TMPB/${base}_gc3" 2 >/dev/null
    "$TMPB/${base}_pir2" 2 >/dev/null
    "$TMPB/${base}_pir3" 2 >/dev/null

    cl2_out="$("$TMPB/${base}_cl2" "$ITERS")"
    cl3_out="$("$TMPB/${base}_cl3" "$ITERS")"
    gc2_out="$("$TMPB/${base}_gc2" "$ITERS")"
    gc3_out="$("$TMPB/${base}_gc3" "$ITERS")"
    pir2_out="$("$TMPB/${base}_pir2" "$ITERS")"
    pir3_out="$("$TMPB/${base}_pir3" "$ITERS")"

    cl2_chk="$(echo "$cl2_out" | awk '{print $1}')"
    cl3_chk="$(echo "$cl3_out" | awk '{print $1}')"
    gc2_chk="$(echo "$gc2_out" | awk '{print $1}')"
    gc3_chk="$(echo "$gc3_out" | awk '{print $1}')"
    pir2_chk="$(echo "$pir2_out" | awk '{print $1}')"
    pir3_chk="$(echo "$pir3_out" | awk '{print $1}')"

    cl2_ms="$(echo "$cl2_out" | awk -F= '{print $3}')"
    cl3_ms="$(echo "$cl3_out" | awk -F= '{print $3}')"
    gc2_ms="$(echo "$gc2_out" | awk -F= '{print $3}')"
    gc3_ms="$(echo "$gc3_out" | awk -F= '{print $3}')"
    pir2_ms="$(echo "$pir2_out" | awk -F= '{print $3}')"
    pir3_ms="$(echo "$pir3_out" | awk -F= '{print $3}')"

    r_cl2="$(awk -v r="$cl2_ms" -v p="$pir3_ms" 'BEGIN { printf "%.1f%%", (r / p) * 100.0 }')"
    r_cl3="$(awk -v r="$cl3_ms" -v p="$pir3_ms" 'BEGIN { printf "%.1f%%", (r / p) * 100.0 }')"
    r_gc2="$(awk -v r="$gc2_ms" -v p="$pir3_ms" 'BEGIN { printf "%.1f%%", (r / p) * 100.0 }')"
    r_gc3="$(awk -v r="$gc3_ms" -v p="$pir3_ms" 'BEGIN { printf "%.1f%%", (r / p) * 100.0 }')"

    status="OK"
    if [ "$cl2_chk" != "$pir2_chk" ] || [ "$cl3_chk" != "$pir2_chk" ] || \
       [ "$gc2_chk" != "$pir2_chk" ] || [ "$gc3_chk" != "$pir2_chk" ] || \
       [ "$pir3_chk" != "$pir2_chk" ]; then
        status="MISMATCH (cl2=$cl2_chk cl3=$cl3_chk gc2=$gc2_chk gc3=$gc3_chk pir2=$pir2_chk pir3=$pir3_chk)"
        failed=1
    fi

    printf "%-18s | %6sms | %6sms | %6sms | %6sms | %7sms | %7sms | %7s | %7s | %7s | %7s | %s\n" \
        "$base" "$cl2_ms" "$cl3_ms" "$gc2_ms" "$gc3_ms" "$pir2_ms" "$pir3_ms" \
        "$r_cl2" "$r_cl3" "$r_gc2" "$r_gc3" "$status"

    all2_cl2="$(add_log "$all2_cl2" "$cl2_ms" "$pir2_ms")"
    all2_cl3="$(add_log "$all2_cl3" "$cl3_ms" "$pir2_ms")"
    all2_gc2="$(add_log "$all2_gc2" "$gc2_ms" "$pir2_ms")"
    all2_gc3="$(add_log "$all2_gc3" "$gc3_ms" "$pir2_ms")"
    all3_cl2="$(add_log "$all3_cl2" "$cl2_ms" "$pir3_ms")"
    all3_cl3="$(add_log "$all3_cl3" "$cl3_ms" "$pir3_ms")"
    all3_gc2="$(add_log "$all3_gc2" "$gc2_ms" "$pir3_ms")"
    all3_gc3="$(add_log "$all3_gc3" "$gc3_ms" "$pir3_ms")"
    all_n=$((all_n + 1))

    # Integer vs Floating-point classification
    if [ "$num_dec" -eq 1 ] || [ "$num_dec" -eq 2 ] || [ "$num_dec" -eq 8 ] || [ "$num_dec" -ge 21 ]; then
        fp2_cl2="$(add_log "$fp2_cl2" "$cl2_ms" "$pir2_ms")"
        fp2_cl3="$(add_log "$fp2_cl3" "$cl3_ms" "$pir2_ms")"
        fp2_gc2="$(add_log "$fp2_gc2" "$gc2_ms" "$pir2_ms")"
        fp2_gc3="$(add_log "$fp2_gc3" "$gc3_ms" "$pir2_ms")"
        fp3_cl2="$(add_log "$fp3_cl2" "$cl2_ms" "$pir3_ms")"
        fp3_cl3="$(add_log "$fp3_cl3" "$cl3_ms" "$pir3_ms")"
        fp3_gc2="$(add_log "$fp3_gc2" "$gc2_ms" "$pir3_ms")"
        fp3_gc3="$(add_log "$fp3_gc3" "$gc3_ms" "$pir3_ms")"
        fp_n=$((fp_n + 1))
    else
        int2_cl2="$(add_log "$int2_cl2" "$cl2_ms" "$pir2_ms")"
        int2_cl3="$(add_log "$int2_cl3" "$cl3_ms" "$pir2_ms")"
        int2_gc2="$(add_log "$int2_gc2" "$gc2_ms" "$pir2_ms")"
        int2_gc3="$(add_log "$int2_gc3" "$gc3_ms" "$pir2_ms")"
        int3_cl2="$(add_log "$int3_cl2" "$cl2_ms" "$pir3_ms")"
        int3_cl3="$(add_log "$int3_cl3" "$cl3_ms" "$pir3_ms")"
        int3_gc2="$(add_log "$int3_gc2" "$gc2_ms" "$pir3_ms")"
        int3_gc3="$(add_log "$int3_gc3" "$gc3_ms" "$pir3_ms")"
        int_n=$((int_n + 1))
    fi

    if [ "$num_dec" -ge 9 ] && [ "$num_dec" -le 18 ]; then
        s172_cl2="$(add_log "$s172_cl2" "$cl2_ms" "$pir2_ms")"
        s172_cl3="$(add_log "$s172_cl3" "$cl3_ms" "$pir2_ms")"
        s172_gc2="$(add_log "$s172_gc2" "$gc2_ms" "$pir2_ms")"
        s172_gc3="$(add_log "$s172_gc3" "$gc3_ms" "$pir2_ms")"
        s173_cl2="$(add_log "$s173_cl2" "$cl2_ms" "$pir3_ms")"
        s173_cl3="$(add_log "$s173_cl3" "$cl3_ms" "$pir3_ms")"
        s173_gc2="$(add_log "$s173_gc2" "$gc2_ms" "$pir3_ms")"
        s173_gc3="$(add_log "$s173_gc3" "$gc3_ms" "$pir3_ms")"
        s17_n=$((s17_n + 1))
    fi

    if [ "$num_dec" -ge 9 ] && [ "$num_dec" -le 20 ]; then
        spe2_cl2="$(add_log "$spe2_cl2" "$cl2_ms" "$pir2_ms")"
        spe2_cl3="$(add_log "$spe2_cl3" "$cl3_ms" "$pir2_ms")"
        spe2_gc2="$(add_log "$spe2_gc2" "$gc2_ms" "$pir2_ms")"
        spe2_gc3="$(add_log "$spe2_gc3" "$gc3_ms" "$pir2_ms")"
        spe3_cl2="$(add_log "$spe3_cl2" "$cl2_ms" "$pir3_ms")"
        spe3_cl3="$(add_log "$spe3_cl3" "$cl3_ms" "$pir3_ms")"
        spe3_gc2="$(add_log "$spe3_gc2" "$gc2_ms" "$pir3_ms")"
        spe3_gc3="$(add_log "$spe3_gc3" "$gc3_ms" "$pir3_ms")"
        spe_n=$((spe_n + 1))
    fi

    if [ "$num_dec" -ge 21 ]; then
        sfp2_cl2="$(add_log "$sfp2_cl2" "$cl2_ms" "$pir2_ms")"
        sfp2_cl3="$(add_log "$sfp2_cl3" "$cl3_ms" "$pir2_ms")"
        sfp2_gc2="$(add_log "$sfp2_gc2" "$gc2_ms" "$pir2_ms")"
        sfp2_gc3="$(add_log "$sfp2_gc3" "$gc3_ms" "$pir2_ms")"
        sfp3_cl2="$(add_log "$sfp3_cl2" "$cl2_ms" "$pir3_ms")"
        sfp3_cl3="$(add_log "$sfp3_cl3" "$cl3_ms" "$pir3_ms")"
        sfp3_gc2="$(add_log "$sfp3_gc2" "$gc2_ms" "$pir3_ms")"
        sfp3_gc3="$(add_log "$sfp3_gc3" "$gc3_ms" "$pir3_ms")"
        sfp_n=$((sfp_n + 1))
    fi
done

echo "-----------------------------------------------------------------------------------------------------------------------------------------------------------"
if [ "$s17_n" -gt 0 ]; then
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM SPECint17 (O2)" "" "" "" "" "" "" \
        "$(fmt_gm "$s172_cl2" "$s17_n")" "$(fmt_gm "$s172_cl3" "$s17_n")" \
        "$(fmt_gm "$s172_gc2" "$s17_n")" "$(fmt_gm "$s172_gc3" "$s17_n")" "$s17_n"
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM SPECint17 (O3)" "" "" "" "" "" "" \
        "$(fmt_gm "$s173_cl2" "$s17_n")" "$(fmt_gm "$s173_cl3" "$s17_n")" \
        "$(fmt_gm "$s173_gc2" "$s17_n")" "$(fmt_gm "$s173_gc3" "$s17_n")" "$s17_n"
fi
if [ "$spe_n" -gt 0 ] && [ "$spe_n" -ne "$s17_n" ]; then
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM SPECint+  (O2)" "" "" "" "" "" "" \
        "$(fmt_gm "$spe2_cl2" "$spe_n")" "$(fmt_gm "$spe2_cl3" "$spe_n")" \
        "$(fmt_gm "$spe2_gc2" "$spe_n")" "$(fmt_gm "$spe2_gc3" "$spe_n")" "$spe_n"
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM SPECint+  (O3)" "" "" "" "" "" "" \
        "$(fmt_gm "$spe3_cl2" "$spe_n")" "$(fmt_gm "$spe3_cl3" "$spe_n")" \
        "$(fmt_gm "$spe3_gc2" "$spe_n")" "$(fmt_gm "$spe3_gc3" "$spe_n")" "$spe_n"
fi
if [ "$int_n" -gt 0 ] && [ "$int_n" -ne "$spe_n" ]; then
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM ALL INT   (O2)" "" "" "" "" "" "" \
        "$(fmt_gm "$int2_cl2" "$int_n")" "$(fmt_gm "$int2_cl3" "$int_n")" \
        "$(fmt_gm "$int2_gc2" "$int_n")" "$(fmt_gm "$int2_gc3" "$int_n")" "$int_n"
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM ALL INT   (O3)" "" "" "" "" "" "" \
        "$(fmt_gm "$int3_cl2" "$int_n")" "$(fmt_gm "$int3_cl3" "$int_n")" \
        "$(fmt_gm "$int3_gc2" "$int_n")" "$(fmt_gm "$int3_gc3" "$int_n")" "$int_n"
fi
if [ "$sfp_n" -gt 0 ]; then
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM SPECfp17  (O2)" "" "" "" "" "" "" \
        "$(fmt_gm "$sfp2_cl2" "$sfp_n")" "$(fmt_gm "$sfp2_cl3" "$sfp_n")" \
        "$(fmt_gm "$sfp2_gc2" "$sfp_n")" "$(fmt_gm "$sfp2_gc3" "$sfp_n")" "$sfp_n"
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM SPECfp17  (O3)" "" "" "" "" "" "" \
        "$(fmt_gm "$sfp3_cl2" "$sfp_n")" "$(fmt_gm "$sfp3_cl3" "$sfp_n")" \
        "$(fmt_gm "$sfp3_gc2" "$sfp_n")" "$(fmt_gm "$sfp3_gc3" "$sfp_n")" "$sfp_n"
fi
if [ "$fp_n" -gt 0 ] && [ "$fp_n" -ne "$sfp_n" ]; then
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM ALL FP    (O2)" "" "" "" "" "" "" \
        "$(fmt_gm "$fp2_cl2" "$fp_n")" "$(fmt_gm "$fp2_cl3" "$fp_n")" \
        "$(fmt_gm "$fp2_gc2" "$fp_n")" "$(fmt_gm "$fp2_gc3" "$fp_n")" "$fp_n"
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM ALL FP    (O3)" "" "" "" "" "" "" \
        "$(fmt_gm "$fp3_cl2" "$fp_n")" "$(fmt_gm "$fp3_cl3" "$fp_n")" \
        "$(fmt_gm "$fp3_gc2" "$fp_n")" "$(fmt_gm "$fp3_gc3" "$fp_n")" "$fp_n"
fi
if [ "$all_n" -gt 0 ] && [ "$all_n" -ne "$sfp_n" ] && [ "$all_n" -ne "$fp_n" ]; then
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM FULL      (O2)" "" "" "" "" "" "" \
        "$(fmt_gm "$all2_cl2" "$all_n")" "$(fmt_gm "$all2_cl3" "$all_n")" \
        "$(fmt_gm "$all2_gc2" "$all_n")" "$(fmt_gm "$all2_gc3" "$all_n")" "$all_n"
    printf "%-18s | %8s | %8s | %8s | %8s | %9s | %9s | %7s | %7s | %7s | %7s | (%d benches)\n" \
        "GM FULL      (O3)" "" "" "" "" "" "" \
        "$(fmt_gm "$all3_cl2" "$all_n")" "$(fmt_gm "$all3_cl3" "$all_n")" \
        "$(fmt_gm "$all3_gc2" "$all_n")" "$(fmt_gm "$all3_gc3" "$all_n")" "$all_n"
fi

if [ "$failed" -ne 0 ]; then
    echo "CHECKSUM MISMATCH DETECTED!" >&2
    exit 1
fi
