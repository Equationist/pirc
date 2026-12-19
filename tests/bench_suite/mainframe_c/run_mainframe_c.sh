#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Mainframe C Benchmark Suite Runner (x86_64 & AArch64):
#   Compares cc-pir/pirc against Clang and GNU GCC on real-world C libraries:
#     zlib, lz4, monocypher, lua, cblas, libxml2
#
# Env knobs:
#   ARCH=aarch64|x86_64   Target architecture (default: host arch)
#   OPT=-O2|-O3           Optimization level (default: -O3)
#   CAPS=...              Optional PIRC --caps profile (e.g., x86-64-v3)
#   BENCHES=all|...       Space-separated subset (default: all)
#   OUT_TSV=path          Output TSV file (default: tests/bench_suite/results/mainframe_c_<arch>.tsv)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
CC_PIR="${CC_PIR:-$ROOT/frontends/cc-pir/cc-pir}"
OPT="${OPT:--O3}"
CAPS="${CAPS:-}"
BENCHES="${BENCHES:-all}"
UP="$SUITE_DIR/.upstream"

ARCH="${ARCH:-$PIR_HOST_ARCH_NORM}"
case "$ARCH" in
    x86_64|x64|amd64) ARCH="x86_64" ;;
    arm64|aarch64)    ARCH="aarch64" ;;
esac

CLANG_ARCH_FLAGS=()
GCC_ARCH_FLAGS=()
CC_PIR_ARCH_FLAGS=()
RUN_PFX=()

if [ "$PIR_HOST_OS" = "Darwin" ]; then
    if [ "$ARCH" = "x86_64" ]; then
        CLANG_ARCH_FLAGS=(-arch x86_64)
        CC_PIR_ARCH_FLAGS=(-arch x86_64)
        if [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
            RUN_PFX=(arch -x86_64)
        fi
    fi
fi

# Discover Clang and genuine GNU GCC
if [ "${CLANG:-}" = "none" ]; then
    CLANG=""
elif [ -z "${CLANG:-}" ]; then
    CLANG="$(pir_find_tool /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang || true)"
fi
if [ "${GCC:-}" = "none" ]; then
    GCC=""
elif [ -z "${GCC:-}" ]; then
    for cand in /opt/homebrew/bin/gcc-16 /opt/homebrew/bin/gcc-15 /opt/homebrew/bin/gcc-14 \
                /usr/local/bin/gcc-16 /usr/local/bin/gcc-15 /usr/local/bin/gcc-14 gcc; do
        if pir_is_real_gcc "$cand" "$ARCH"; then
            GCC="$cand"
            break
        fi
    done
fi
# On Apple Silicon targeting x86_64, native arm64 Homebrew gcc cannot emit x86_64.
if [ "$PIR_HOST_OS" = "Darwin" ] && [ "$ARCH" = "x86_64" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
    GCC=""
fi

# Ensure upstream C libraries are fetched
"$SUITE_DIR/fetch_upstream.sh" c

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/mainframe_c_${ARCH}.tsv}"

TMPB="$(mktemp -d "${TMPDIR:-/tmp}/pirc_mfc.XXXXXX")"
trap 'rm -rf "$TMPB"' EXIT

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

get_text_size() {
    local bin="$1"
    if [ "$PIR_HOST_OS" = "Darwin" ]; then
        size "$bin" 2>/dev/null | awk 'NR==2{print $1}' || echo 0
    else
        size "$bin" 2>/dev/null | awk 'NR==2{print $1}' || echo 0
    fi
}

# Generate minimal pure-C libxml2 config.h + xmlversion.h in $TMPB/xmlcfg
setup_libxml2_cfg() {
    mkdir -p "$TMPB/xmlcfg/libxml"
    cat > "$TMPB/xmlcfg/config.h" <<'EOF'
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_FCNTL_H 1
#define HAVE_ERRNO_H 1
#define HAVE_MATH_H 1
#define HAVE_TIME_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_GETTIMEOFDAY 1
#define HAVE_MMAP 0
#define HAVE_DECL_MMAP 0
#define XML_SOCKLEN_T socklen_t
#define SEND_ARG2_CAST
#define GETHOSTBYNAME_ARG_CAST
EOF
    sed \
        -e 's/@VERSION@/2.12.9/g' \
        -e 's/@LIBXML_VERSION_NUMBER@/21209/g' \
        -e 's/@LIBXML_VERSION_EXTRA@//g' \
        -e 's/@WITH_THREADS@/0/g' \
        -e 's/@WITH_THREAD_ALLOC@/0/g' \
        -e 's/@WITH_TREE@/1/g' \
        -e 's/@WITH_OUTPUT@/1/g' \
        -e 's/@WITH_PUSH@/1/g' \
        -e 's/@WITH_READER@/0/g' \
        -e 's/@WITH_PATTERN@/0/g' \
        -e 's/@WITH_WRITER@/0/g' \
        -e 's/@WITH_SAX1@/1/g' \
        -e 's/@WITH_FTP@/0/g' \
        -e 's/@WITH_HTTP@/0/g' \
        -e 's/@WITH_VALID@/1/g' \
        -e 's/@WITH_HTML@/0/g' \
        -e 's/@WITH_LEGACY@/0/g' \
        -e 's/@WITH_C14N@/0/g' \
        -e 's/@WITH_CATALOG@/0/g' \
        -e 's/@WITH_XPATH@/1/g' \
        -e 's/@WITH_XPTR@/0/g' \
        -e 's/@WITH_XPTR_LOCS@/0/g' \
        -e 's/@WITH_XINCLUDE@/0/g' \
        -e 's/@WITH_ICONV@/0/g' \
        -e 's/@WITH_ICU@/0/g' \
        -e 's/@WITH_ISO8859X@/1/g' \
        -e 's/@WITH_DEBUG@/0/g' \
        -e 's/@WITH_REGEXPS@/0/g' \
        -e 's/@WITH_RELAXNG@/0/g' \
        -e 's/@WITH_SCHEMAS@/0/g' \
        -e 's/@WITH_SCHEMATRON@/0/g' \
        -e 's/@WITH_MODULES@/0/g' \
        -e 's/@MODULE_EXTENSION@/.so/g' \
        -e 's/@WITH_ZLIB@/0/g' \
        -e 's/@WITH_LZMA@/0/g' \
        -e 's/@WITH_TRIO@/0/g' \
        -e 's/@WITH_MEM_DEBUG@/0/g' \
        -e 's/@WITH_RUN_DEBUG@/0/g' \
        -e 's/@WITH_[A-Z0-9_]*@/0/g' \
        "$UP/libxml2/include/libxml/xmlversion.h.in" > "$TMPB/xmlcfg/libxml/xmlversion.h"
}

compile_and_link() {
    local cname="$1"
    local out_bin="$2"
    shift 2
    local cflags=()
    local srcs=()
    local mode="flags"
    for a in "$@"; do
        if [ "$a" = "--" ]; then mode="srcs"; continue; fi
        if [ "$mode" = "flags" ]; then cflags+=("$a"); else srcs+=("$a"); fi
    done

    local objs=()
    local idx=0
    local odir="$TMPB/obj_${cname}_$(basename "$out_bin")"
    mkdir -p "$odir"
    for s in "${srcs[@]}"; do
        idx=$((idx + 1))
        local obj="$odir/f_${idx}.o"
        case "$cname" in
            pirc)
                if [ -n "$CAPS" ]; then
                    local pir="$odir/f_${idx}.pir"
                    "$CC_PIR" ${CC_PIR_ARCH_FLAGS[@]+"${CC_PIR_ARCH_FLAGS[@]}"} \
                        --pirc="$PIRC" --emit-pir -S ${cflags[@]+"${cflags[@]}"} "$s" -o "$pir" 2>"$TMPB/cerr.txt" || return 1
                    local ptgt=""
                    if [ "$PIR_HOST_OS" = "Darwin" ]; then ptgt="${ARCH}-apple-darwin"; else ptgt="${ARCH}-unknown-linux-gnu"; fi
                    "$PIRC" --target="$ptgt" --caps="$CAPS" "$OPT" -c "$pir" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                else
                    "$CC_PIR" ${CC_PIR_ARCH_FLAGS[@]+"${CC_PIR_ARCH_FLAGS[@]}"} \
                        --pirc="$PIRC" "$OPT" ${cflags[@]+"${cflags[@]}"} -c "$s" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                fi
                ;;
            clang)
                local extra=()
                if [ "$CAPS" = "x86-64-v3" ] && [ "$ARCH" = "x86_64" ]; then extra=(-march=x86-64-v3); fi
                "$CLANG" ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} ${extra[@]+"${extra[@]}"} \
                    "$OPT" ${cflags[@]+"${cflags[@]}"} -c "$s" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                ;;
            gcc)
                local extra=()
                if [ "$CAPS" = "x86-64-v3" ] && [ "$ARCH" = "x86_64" ]; then extra=(-march=x86-64-v3); fi
                "$GCC" ${GCC_ARCH_FLAGS[@]+"${GCC_ARCH_FLAGS[@]}"} ${extra[@]+"${extra[@]}"} \
                    "$OPT" ${cflags[@]+"${cflags[@]}"} -c "$s" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                ;;
        esac
        objs+=("$obj")
    done

    # Link with native system C compiler driver
    local linker="${CLANG:-cc}"
    if [ "$cname" = "gcc" ] && [ -n "$GCC" ]; then linker="$GCC"; fi
    if [ "$cname" = "pirc" ]; then
        "$linker" ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} "${objs[@]}" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
    elif [ "$cname" = "clang" ]; then
        "$CLANG" ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} "${objs[@]}" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
    else
        "$GCC" ${GCC_ARCH_FLAGS[@]+"${GCC_ARCH_FLAGS[@]}"} "${objs[@]}" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
    fi
}

echo "=== Mainframe C Benchmark Suite (arch=${ARCH}, opt=${OPT}, caps=${CAPS:-default}) ==="
echo "  pirc : $("$PIRC" --version)"
echo "  clang: ${CLANG:-none}"
echo "  gcc  : ${GCC:-none}"
if [ "$PIR_HOST_OS" = "Darwin" ] && [ "$ARCH" = "x86_64" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
    echo "  NOTE : Running x86_64 under Rosetta 2 (valid for correctness; use native x86_64 for final timings)"
fi
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

COMPILERS=(pirc)
[ -n "$CLANG" ] && COMPILERS+=(clang)
[ -n "$GCC" ]   && COMPILERS+=(gcc)

run_one_bench() {
    local bname="$1"
    shift
    local ref_chk=""
    for comp in "${COMPILERS[@]}"; do
        local bin="$TMPB/${bname}_${comp}"
        if ! compile_and_link "$comp" "$bin" "$@"; then
            echo "  [$bname/$comp] BUILD FAIL:"
            head -n 8 "$TMPB/cerr.txt" | sed 's/^/    /'
            printf "%s\t%s\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" "$comp" >> "$OUT_TSV"
            continue
        fi
        local sz
        sz="$(get_text_size "$bin")"
        set +e
        local out
        out="$(${RUN_PFX[@]+"${RUN_PFX[@]}"} "$bin" 2>"$TMPB/rerr.txt")"
        local rc=$?
        set -e
        if [ "$rc" -ne 0 ]; then
            echo "  [$bname/$comp] RUN FAIL (rc=$rc)"
            cat "$TMPB/rerr.txt" | head -n 5 | sed 's/^/    /'
            printf "%s\t%s\t0\t0\t%s\t\tRUN_FAIL\n" "$bname" "$comp" "$sz" >> "$OUT_TSV"
            continue
        fi
        local med min chk
        med="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MEDIAN_MS=/){sub(/^MEDIAN_MS=/,"",$i); print $i}}')"
        min="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MIN_MS=/){sub(/^MIN_MS=/,"",$i); print $i}}')"
        chk="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^CHK=/){sub(/^CHK=/,"",$i); print $i}}')"
        local st="OK"
        if [ -z "$ref_chk" ]; then
            ref_chk="$chk"
        elif [ "$chk" != "$ref_chk" ]; then
            st="CHK_MISMATCH"
        fi
        printf "  %-12s %-6s %8s ms  (min %7s ms)  .text=%7s B  %s  [%s]\n" \
            "$bname" "$comp" "$med" "$min" "$sz" "$chk" "$st"
        printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n" \
            "$bname" "$comp" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
    done
}

# 1. zlib
if want_bench zlib; then
    Z="$UP/zlib"
    run_one_bench zlib \
        -I"$Z" -Wno-deprecated-non-prototype -- \
        "$Z/adler32.c" "$Z/compress.c" "$Z/crc32.c" "$Z/deflate.c" \
        "$Z/inffast.c" "$Z/inflate.c" "$Z/inftrees.c" "$Z/trees.c" \
        "$Z/uncompr.c" "$Z/zutil.c" \
        "$SCRIPT_DIR/bench_zlib.c"
fi

# 2. lz4
if want_bench lz4; then
    L="$UP/lz4/lib"
    run_one_bench lz4 \
        -I"$L" -- \
        "$L/lz4.c" "$SCRIPT_DIR/bench_lz4.c"
fi

# 3. monocypher
if want_bench monocypher; then
    M="$UP/monocypher/src"
    run_one_bench monocypher \
        -I"$M" -- \
        "$M/monocypher.c" "$SCRIPT_DIR/bench_monocypher.c"
fi

# 4. Lua 5.4
if want_bench lua; then
    LUA="$UP/lua/src"
    LUA_SRCS=()
    for f in lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes \
             lparser lstate lstring ltable ltm lundump lvm lzio \
             lauxlib lbaselib lcorolib ldblib liolib lmathlib loslib lstrlib ltablib lutf8lib loadlib linit; do
        LUA_SRCS+=("$LUA/${f}.c")
    done
    run_one_bench lua \
        -I"$LUA" -- \
        "${LUA_SRCS[@]}" "$SCRIPT_DIR/bench_lua.c"
fi

# 5. Reference C BLAS
if want_bench cblas; then
    run_one_bench cblas \
        -- "$SCRIPT_DIR/bench_cblas.c"
fi

# 6. yyjson (JSON parse/walk/write)
if want_bench yyjson; then
    Y="$UP/yyjson/src"
    run_one_bench yyjson \
        -I"$Y" -- \
        "$Y/yyjson.c" "$SCRIPT_DIR/bench_yyjson.c"
fi

# 7. xxHash (XXH64 + XXH3 scalar hashing)
if want_bench xxhash; then
    H="$UP/xxhash"
    run_one_bench xxhash \
        -I"$H" -- \
        "$SCRIPT_DIR/bench_xxhash.c"
fi

# 8. KissFFT (mixed-radix 2/3/4/5 complex & real FFT)
if want_bench kissfft; then
    K="$UP/kissfft"
    run_one_bench kissfft \
        -I"$K" -- \
        "$K/kiss_fft.c" "$K/kiss_fftr.c" "$SCRIPT_DIR/bench_kissfft.c"
fi

# 9. libxml2 (DOM parse + walk + XPath)
if want_bench libxml2; then
    setup_libxml2_cfg
    X="$UP/libxml2"
    XML_SRCS=(
        "$X/buf.c" "$X/chvalid.c" "$X/dict.c" "$X/encoding.c" "$X/entities.c"
        "$X/error.c" "$X/globals.c" "$X/hash.c" "$X/list.c" "$X/parser.c"
        "$X/parserInternals.c" "$X/SAX2.c" "$X/threads.c" "$X/tree.c"
        "$X/uri.c" "$X/valid.c" "$X/xmlIO.c" "$X/xmlmemory.c" "$X/xmlsave.c"
        "$X/xmlstring.c" "$X/xpath.c"
        "$SCRIPT_DIR/bench_libxml2.c"
    )
    run_one_bench libxml2 \
        -I"$TMPB/xmlcfg" -I"$X/include" -I"$X" -DHAVE_CONFIG_H -DLIBXML_STATIC -- \
        "${XML_SRCS[@]}"
fi

python3 "$SUITE_DIR/lib/stats_report.py" mainframe "$OUT_TSV" clang
echo ""
echo "Results written to: $OUT_TSV"
