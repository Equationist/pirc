#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Mainframe C Benchmark Suite Runner (x86_64 & AArch64):
#   Compares cc-pir/pirc against Clang and GNU GCC on real-world C libraries:
#     zlib, lz4, monocypher, lua, cblas, yyjson, xxhash, kissfft, libxml2,
#     bzip2, zstd, pcre2, libbf, stb, sqlite3, brotli, libpng, bearssl,
#     cmark, libyaml, duktape, qhull, opus, zfp, btree, picosat, plutovg, dr_mp3
#
# Env knobs:
#   ARCH=aarch64|x86_64   Target architecture (default: host arch)
#   OPT=-O2|-O3           Optimization level (default: -O3)
#   CAPS=...              Optional PIRC --caps profile (e.g., baseline, x86-64-v3)
#   LTO=0|1               Enable -flto for cc-pir, clang, and gcc (default: 0)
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
LTO="${LTO:-0}"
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

STATS_REPORT="$TMPB/stats_report"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/lib/stats_report.c" -o "$STATS_REPORT" -lm

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

get_text_size() {
    local bin="$1"
    if [ "$PIR_HOST_OS" = "Darwin" ]; then
        size "$bin" 2>/dev/null | awk 'NR==2{print $1}' || echo 0
    else
        size -A "$bin" 2>/dev/null | awk '$1==".text"{print $2; found=1} END{if(!found) print 0}' || echo 0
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

# Generate minimal pure-C PCRE2 config.h + pcre2.h + pcre2_chartables.c in $TMPB/pcre2cfg
setup_pcre2_cfg() {
    mkdir -p "$TMPB/pcre2cfg"
    cp "$UP/pcre2/src/config.h.generic" "$TMPB/pcre2cfg/config.h"
    cp "$UP/pcre2/src/pcre2.h.generic" "$TMPB/pcre2cfg/pcre2.h"
    cp "$UP/pcre2/src/pcre2_chartables.c.dist" "$TMPB/pcre2cfg/pcre2_chartables.c"
}

# Generate minimal pure-C cmark config/export/version headers in $TMPB/cmarkcfg
setup_cmark_cfg() {
    mkdir -p "$TMPB/cmarkcfg"
    cat > "$TMPB/cmarkcfg/cmark_export.h" <<'EOF'
#define CMARK_EXPORT
#define CMARK_NO_EXPORT
EOF
    cat > "$TMPB/cmarkcfg/cmark_version.h" <<'EOF'
#define CMARK_VERSION ((0 << 16) | (31 << 8) | 1)
#define CMARK_VERSION_STRING "0.31.1"
EOF
    cat > "$TMPB/cmarkcfg/config.h" <<'EOF'
#define HAVE_STDBOOL_H 1
#define HAVE___BUILTIN_EXPECT 0
EOF
}

# Generate prebuilt libpng pnglibconf.h in $TMPB/pngcfg
setup_libpng_cfg() {
    mkdir -p "$TMPB/pngcfg"
    cp "$UP/libpng/scripts/pnglibconf.h.prebuilt" "$TMPB/pngcfg/pnglibconf.h"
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
    local lto_flag=()
    if [ "$LTO" = "1" ]; then lto_flag=(-flto); fi
    local pirc_caps_flag=()
    if [ -n "$CAPS" ] && [ "$CAPS" != "baseline" ]; then pirc_caps_flag=(--caps="$CAPS"); fi
    local march_flag=()
    if [ "$ARCH" = "x86_64" ]; then
        case "$CAPS" in
            baseline) march_flag=(-march=x86-64) ;;
            x86-64-v3|x86-64-v4|native) march_flag=(-march="$CAPS") ;;
        esac
    fi
    for s in "${srcs[@]}"; do
        idx=$((idx + 1))
        local obj="$odir/f_${idx}.o"
        case "$cname" in
            pirc)
                "$CC_PIR" ${CC_PIR_ARCH_FLAGS[@]+"${CC_PIR_ARCH_FLAGS[@]}"} \
                    --pirc="$PIRC" "$OPT" ${pirc_caps_flag[@]+"${pirc_caps_flag[@]}"} ${lto_flag[@]+"${lto_flag[@]}"} \
                    ${cflags[@]+"${cflags[@]}"} -c "$s" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                ;;
            clang)
                "$CLANG" ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} ${march_flag[@]+"${march_flag[@]}"} \
                    "$OPT" ${lto_flag[@]+"${lto_flag[@]}"} ${cflags[@]+"${cflags[@]}"} -c "$s" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                ;;
            gcc)
                "$GCC" ${GCC_ARCH_FLAGS[@]+"${GCC_ARCH_FLAGS[@]}"} ${march_flag[@]+"${march_flag[@]}"} \
                    "$OPT" ${lto_flag[@]+"${lto_flag[@]}"} ${cflags[@]+"${cflags[@]}"} -c "$s" -o "$obj" 2>"$TMPB/cerr.txt" || return 1
                ;;
        esac
        objs+=("$obj")
    done

    # Link with native system C compiler driver (or cc-pir driver when LTO=1 merges PIR objects)
    local linker="${CLANG:-cc}"
    if [ "$cname" = "gcc" ] && [ -n "$GCC" ]; then linker="$GCC"; fi
    if [ "$cname" = "pirc" ]; then
        if [ "$LTO" = "1" ]; then
            "$CC_PIR" ${CC_PIR_ARCH_FLAGS[@]+"${CC_PIR_ARCH_FLAGS[@]}"} \
                --pirc="$PIRC" "$OPT" ${pirc_caps_flag[@]+"${pirc_caps_flag[@]}"} -flto "${objs[@]}" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
        else
            "$linker" ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} "${objs[@]}" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
        fi
    elif [ "$cname" = "clang" ]; then
        "$CLANG" ${CLANG_ARCH_FLAGS[@]+"${CLANG_ARCH_FLAGS[@]}"} ${march_flag[@]+"${march_flag[@]}"} ${lto_flag[@]+"${lto_flag[@]}"} "${objs[@]}" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
    else
        "$GCC" ${GCC_ARCH_FLAGS[@]+"${GCC_ARCH_FLAGS[@]}"} ${march_flag[@]+"${march_flag[@]}"} ${lto_flag[@]+"${lto_flag[@]}"} "${objs[@]}" -lm -o "$out_bin" 2>"$TMPB/cerr.txt" || return 1
    fi
}

echo "=== Mainframe C Benchmark Suite (arch=${ARCH}, opt=${OPT}, caps=${CAPS:-default}, lto=${LTO}) ==="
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
        if [ -n "${KEEP_BENCH_BIN_DIR:-}" ]; then
            mkdir -p "$KEEP_BENCH_BIN_DIR"
            cp "$bin" "$KEEP_BENCH_BIN_DIR/"
        fi
        set +e
        local out
        out="$(${RUN_PFX[@]+"${RUN_PFX[@]}"} "$bin" 2>"$TMPB/rerr.txt")"
        local rc=$?
        set -e
        if [ "$rc" -ne 0 ]; then
            echo "  [$bname/$comp] RUN FAIL (rc=$rc)"
            cat "$TMPB/rerr.txt" | head -n 5 | sed 's/^/    /'
            printf "%s\t%s\t0\t0\t%s\t\tRUN_FAIL(rc=%s)\n" "$bname" "$comp" "$sz" "$rc" >> "$OUT_TSV"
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

# 10. bzip2 (Burrows-Wheeler block sorting + MTF + Huffman)
if want_bench bzip2; then
    BZ="$UP/bzip2"
    run_one_bench bzip2 \
        -I"$BZ" -- \
        "$BZ/blocksort.c" "$BZ/huffman.c" "$BZ/crctable.c" "$BZ/randtable.c" \
        "$BZ/compress.c" "$BZ/decompress.c" "$BZ/bzlib.c" \
        "$SCRIPT_DIR/bench_bzip2.c"
fi

# 11. Zstandard (FSE/ANS + LZ77 + Huffman)
if want_bench zstd; then
    ZS="$UP/zstd/lib"
    ZSTD_SRCS=(
        "$ZS/common/debug.c" "$ZS/common/entropy_common.c" "$ZS/common/error_private.c"
        "$ZS/common/fse_decompress.c" "$ZS/common/xxhash.c" "$ZS/common/zstd_common.c"
        "$ZS/compress/fse_compress.c" "$ZS/compress/hist.c" "$ZS/compress/huf_compress.c"
        "$ZS/compress/zstd_compress.c" "$ZS/compress/zstd_compress_literals.c"
        "$ZS/compress/zstd_compress_sequences.c" "$ZS/compress/zstd_compress_superblock.c"
        "$ZS/compress/zstd_double_fast.c" "$ZS/compress/zstd_fast.c"
        "$ZS/compress/zstd_lazy.c" "$ZS/compress/zstd_ldm.c" "$ZS/compress/zstd_opt.c"
        "$ZS/decompress/huf_decompress.c" "$ZS/decompress/zstd_ddict.c"
        "$ZS/decompress/zstd_decompress.c" "$ZS/decompress/zstd_decompress_block.c"
        "$SCRIPT_DIR/bench_zstd.c"
    )
    run_one_bench zstd \
        -I"$ZS" -I"$ZS/common" -DZSTD_DISABLE_ASM=1 -- \
        "${ZSTD_SRCS[@]}"
fi

# 12. PCRE2 (regex compile, NFA backtracking & DFA match)
if want_bench pcre2; then
    setup_pcre2_cfg
    P2="$UP/pcre2/src"
    PCRE2_SRCS=(
        "$P2/pcre2_auto_possess.c" "$TMPB/pcre2cfg/pcre2_chartables.c"
        "$P2/pcre2_chkdint.c" "$P2/pcre2_compile.c" "$P2/pcre2_config.c"
        "$P2/pcre2_context.c" "$P2/pcre2_dfa_match.c" "$P2/pcre2_error.c"
        "$P2/pcre2_extuni.c" "$P2/pcre2_find_bracket.c" "$P2/pcre2_maketables.c"
        "$P2/pcre2_match.c" "$P2/pcre2_match_data.c" "$P2/pcre2_newline.c"
        "$P2/pcre2_ord2utf.c" "$P2/pcre2_pattern_info.c" "$P2/pcre2_script_run.c"
        "$P2/pcre2_string_utils.c" "$P2/pcre2_study.c" "$P2/pcre2_substitute.c"
        "$P2/pcre2_substring.c" "$P2/pcre2_tables.c" "$P2/pcre2_ucd.c"
        "$P2/pcre2_valid_utf.c" "$P2/pcre2_xclass.c"
        "$SCRIPT_DIR/bench_pcre2.c"
    )
    run_one_bench pcre2 \
        -I"$TMPB/pcre2cfg" -I"$P2" -DHAVE_CONFIG_H -DPCRE2_CODE_UNIT_WIDTH=8 -DPCRE2_STATIC -- \
        "${PCRE2_SRCS[@]}"
fi

# 13. LibBF (arbitrary-precision floating-point & integer arithmetic, Chudnovsky pi, NTT mul)
if want_bench libbf; then
    BF="$UP/libbf"
    run_one_bench libbf \
        -I"$BF" -U__AVX2__ -- \
        "$BF/cutils.c" "$BF/libbf.c" "$SCRIPT_DIR/bench_libbf.c"
fi

# 14. stb (Perlin texture synthesis, PNG/JPEG encode & decode, DXT5 compression)
if want_bench stb; then
    STB="$UP/stb"
    run_one_bench stb \
        -I"$STB" -- \
        "$SCRIPT_DIR/bench_stb.c"
fi

# 15. SQLite 3 (in-memory B-tree DB engine, SQL parser, VDBE VM, joins & aggregates)
if want_bench sqlite3; then
    SQ="$UP/sqlite3"
    run_one_bench sqlite3 \
        -I"$SQ" -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION=1 \
        -DSQLITE_OMIT_WAL=1 -DSQLITE_TEMP_STORE=3 -DSQLITE_DQS=0 -- \
        "$SQ/sqlite3.c" "$SCRIPT_DIR/bench_sqlite3.c"
fi

# 16. Brotli (Google web compression: LZ77 + context-modeled Huffman + static dictionary)
if want_bench brotli; then
    BR="$UP/brotli/c"
    BROTLI_SRCS=(
        "$BR/common/constants.c" "$BR/common/context.c" "$BR/common/dictionary.c"
        "$BR/common/platform.c" "$BR/common/shared_dictionary.c" "$BR/common/transform.c"
        "$BR/dec/bit_reader.c" "$BR/dec/decode.c" "$BR/dec/huffman.c" "$BR/dec/state.c"
        "$BR/enc/backward_references.c" "$BR/enc/backward_references_hq.c"
        "$BR/enc/bit_cost.c" "$BR/enc/block_splitter.c" "$BR/enc/brotli_bit_stream.c"
        "$BR/enc/cluster.c" "$BR/enc/command.c" "$BR/enc/compound_dictionary.c"
        "$BR/enc/compress_fragment.c" "$BR/enc/compress_fragment_two_pass.c"
        "$BR/enc/dictionary_hash.c" "$BR/enc/encode.c" "$BR/enc/encoder_dict.c"
        "$BR/enc/entropy_encode.c" "$BR/enc/fast_log.c" "$BR/enc/histogram.c"
        "$BR/enc/literal_cost.c" "$BR/enc/memory.c" "$BR/enc/metablock.c"
        "$BR/enc/static_dict.c" "$BR/enc/utf8_util.c"
        "$SCRIPT_DIR/bench_brotli.c"
    )
    run_one_bench brotli \
        -I"$BR/include" -- \
        "${BROTLI_SRCS[@]}"
fi

# 17. libpng (PNG Reference Library encode + decode with zlib)
if want_bench libpng; then
    setup_libpng_cfg
    PNG="$UP/libpng"
    Z="$UP/zlib"
    PNG_SRCS=(
        "$PNG/png.c" "$PNG/pngerror.c" "$PNG/pngget.c" "$PNG/pngmem.c"
        "$PNG/pngpread.c" "$PNG/pngread.c" "$PNG/pngrio.c" "$PNG/pngrtran.c"
        "$PNG/pngrutil.c" "$PNG/pngset.c" "$PNG/pngtrans.c" "$PNG/pngwio.c"
        "$PNG/pngwrite.c" "$PNG/pngwtran.c" "$PNG/pngwutil.c"
        "$Z/adler32.c" "$Z/crc32.c" "$Z/deflate.c" "$Z/inffast.c"
        "$Z/inflate.c" "$Z/inftrees.c" "$Z/trees.c" "$Z/zutil.c"
        "$SCRIPT_DIR/bench_libpng.c"
    )
    run_one_bench libpng \
        -I"$TMPB/pngcfg" -I"$PNG" -I"$Z" \
        -DPNG_ARM_NEON_OPT=0 -DPNG_INTEL_SSE_OPT=0 -DPNG_POWERPC_VSX_OPT=0 \
        -Wno-deprecated-non-prototype -- \
        "${PNG_SRCS[@]}"
fi

# 18. BearSSL (pure portable C99 TLS crypto: AES-128-GCM, SHA-256/512, RSA-1024, ECDSA P-256)
if want_bench bearssl; then
    BS="$UP/bearssl"
    BEAR_SRCS=(
        "$BS/src/aead/gcm.c"
        "$BS/src/codec/ccopy.c" "$BS/src/codec/dec16be.c" "$BS/src/codec/dec32be.c"
        "$BS/src/codec/dec32le.c" "$BS/src/codec/dec64be.c" "$BS/src/codec/enc16be.c"
        "$BS/src/codec/enc32be.c" "$BS/src/codec/enc32le.c" "$BS/src/codec/enc64be.c"
        "$BS/src/hash/dig_oid.c" "$BS/src/hash/dig_size.c"
        "$BS/src/hash/ghash_ctmul64.c" "$BS/src/hash/sha2big.c" "$BS/src/hash/sha2small.c"
        "$BS/src/mac/hmac.c" "$BS/src/rand/hmac_drbg.c"
        "$BS/src/symcipher/aes_common.c" "$BS/src/symcipher/aes_ct64.c"
        "$BS/src/symcipher/aes_ct64_ctr.c" "$BS/src/symcipher/aes_ct64_enc.c"
        "$BS/src/int/i31_add.c" "$BS/src/int/i31_bitlen.c" "$BS/src/int/i31_decmod.c"
        "$BS/src/int/i31_decode.c" "$BS/src/int/i31_decred.c" "$BS/src/int/i31_encode.c"
        "$BS/src/int/i31_fmont.c" "$BS/src/int/i31_iszero.c" "$BS/src/int/i31_moddiv.c"
        "$BS/src/int/i31_modpow.c" "$BS/src/int/i31_modpow2.c" "$BS/src/int/i31_montmul.c"
        "$BS/src/int/i31_mulacc.c" "$BS/src/int/i31_muladd.c" "$BS/src/int/i31_ninv31.c"
        "$BS/src/int/i31_reduce.c" "$BS/src/int/i31_rshift.c" "$BS/src/int/i31_sub.c"
        "$BS/src/int/i31_tmont.c" "$BS/src/int/i32_div32.c"
        "$BS/src/rsa/rsa_i31_keygen.c" "$BS/src/rsa/rsa_i31_keygen_inner.c"
        "$BS/src/rsa/rsa_i31_pkcs1_sign.c" "$BS/src/rsa/rsa_i31_pkcs1_vrfy.c"
        "$BS/src/rsa/rsa_i31_priv.c" "$BS/src/rsa/rsa_i31_pub.c"
        "$BS/src/rsa/rsa_pkcs1_sig_pad.c" "$BS/src/rsa/rsa_pkcs1_sig_unpad.c"
        "$BS/src/ec/ec_keygen.c" "$BS/src/ec/ec_p256_m31.c" "$BS/src/ec/ec_pubkey.c"
        "$BS/src/ec/ec_secp256r1.c" "$BS/src/ec/ec_secp384r1.c" "$BS/src/ec/ec_secp521r1.c"
        "$BS/src/ec/ecdsa_i31_bits.c"
        "$BS/src/ec/ecdsa_i31_sign_raw.c" "$BS/src/ec/ecdsa_i31_vrfy_raw.c"
        "$SCRIPT_DIR/bench_bearssl.c"
    )
    run_one_bench bearssl \
        -I"$BS/inc" -I"$BS/src" -- \
        "${BEAR_SRCS[@]}"
fi

# 19. cmark (CommonMark Markdown parser, AST builder, and HTML renderer)
if want_bench cmark; then
    setup_cmark_cfg
    CM="$UP/cmark/src"
    CMARK_SRCS=(
        "$CM/blocks.c" "$CM/buffer.c" "$CM/cmark.c" "$CM/cmark_ctype.c"
        "$CM/commonmark.c" "$CM/houdini_href_e.c" "$CM/houdini_html_e.c"
        "$CM/houdini_html_u.c" "$CM/html.c" "$CM/inlines.c" "$CM/iterator.c"
        "$CM/node.c" "$CM/references.c" "$CM/render.c" "$CM/scanners.c"
        "$CM/utf8.c"
        "$SCRIPT_DIR/bench_cmark.c"
    )
    run_one_bench cmark \
        -I"$TMPB/cmarkcfg" -I"$CM" -- \
        "${CMARK_SRCS[@]}"
fi

# 20. LibYAML (YAML 1.1 lexer, streaming event parser, DOM loader, emitter)
if want_bench libyaml; then
    YM="$UP/libyaml"
    run_one_bench libyaml \
        -I"$YM/include" -I"$YM/src" \
        -DYAML_VERSION_MAJOR=0 -DYAML_VERSION_MINOR=2 -DYAML_VERSION_PATCH=5 \
        '-DYAML_VERSION_STRING="0.2.5"' -DYAML_DECLARE_STATIC -- \
        "$YM/src/api.c" "$YM/src/dumper.c" "$YM/src/emitter.c" \
        "$YM/src/loader.c" "$YM/src/parser.c" "$YM/src/reader.c" \
        "$YM/src/scanner.c" "$YM/src/writer.c" \
        "$SCRIPT_DIR/bench_libyaml.c"
fi

# 21. Duktape (portable C89/C99 ECMAScript E5.1 VM, compiler, GC, JSON, RegExp)
if want_bench duktape; then
    DK="$UP/duktape/src"
    run_one_bench duktape \
        -I"$DK" -- \
        "$DK/duktape.c" "$SCRIPT_DIR/bench_duktape.c"
fi

# 22. Qhull (reentrant 3D convex hull & 3D Delaunay computational geometry)
if want_bench qhull; then
    QH="$UP/qhull/src"
    QHULL_SRCS=(
        "$QH/libqhull_r/geom_r.c" "$QH/libqhull_r/geom2_r.c"
        "$QH/libqhull_r/global_r.c" "$QH/libqhull_r/io_r.c"
        "$QH/libqhull_r/libqhull_r.c" "$QH/libqhull_r/mem_r.c"
        "$QH/libqhull_r/merge_r.c" "$QH/libqhull_r/poly_r.c"
        "$QH/libqhull_r/poly2_r.c" "$QH/libqhull_r/qset_r.c"
        "$QH/libqhull_r/random_r.c" "$QH/libqhull_r/stat_r.c"
        "$QH/libqhull_r/user_r.c" "$QH/libqhull_r/usermem_r.c"
        "$QH/libqhull_r/userprintf_r.c"
        "$SCRIPT_DIR/bench_qhull.c"
    )
    run_one_bench qhull \
        -I"$QH" -- \
        "${QHULL_SRCS[@]}"
fi

# 23. Opus (IETF RFC 6716 pure-C audio codec: CELT MDCT/range-coder + SILK LPC)
if want_bench opus; then
    OP="$UP/opus"
    OPUS_SRCS=(
        "$OP/celt/bands.c" "$OP/celt/celt.c" "$OP/celt/celt_decoder.c"
        "$OP/celt/celt_encoder.c" "$OP/celt/celt_lpc.c" "$OP/celt/cwrs.c"
        "$OP/celt/entcode.c" "$OP/celt/entdec.c" "$OP/celt/entenc.c"
        "$OP/celt/kiss_fft.c" "$OP/celt/laplace.c" "$OP/celt/mathops.c"
        "$OP/celt/mdct.c" "$OP/celt/modes.c" "$OP/celt/pitch.c"
        "$OP/celt/quant_bands.c" "$OP/celt/rate.c" "$OP/celt/vq.c"
        "$OP/silk/A2NLSF.c" "$OP/silk/CNG.c" "$OP/silk/HP_variable_cutoff.c"
        "$OP/silk/LPC_analysis_filter.c" "$OP/silk/LPC_fit.c"
        "$OP/silk/LPC_inv_pred_gain.c" "$OP/silk/LP_variable_cutoff.c"
        "$OP/silk/NLSF2A.c" "$OP/silk/NLSF_VQ.c" "$OP/silk/NLSF_VQ_weights_laroia.c"
        "$OP/silk/NLSF_decode.c" "$OP/silk/NLSF_del_dec_quant.c"
        "$OP/silk/NLSF_encode.c" "$OP/silk/NLSF_stabilize.c" "$OP/silk/NLSF_unpack.c"
        "$OP/silk/NSQ.c" "$OP/silk/NSQ_del_dec.c" "$OP/silk/PLC.c"
        "$OP/silk/VAD.c" "$OP/silk/VQ_WMat_EC.c" "$OP/silk/ana_filt_bank_1.c"
        "$OP/silk/biquad_alt.c" "$OP/silk/bwexpander.c" "$OP/silk/bwexpander_32.c"
        "$OP/silk/check_control_input.c" "$OP/silk/code_signs.c"
        "$OP/silk/control_SNR.c" "$OP/silk/control_audio_bandwidth.c"
        "$OP/silk/control_codec.c" "$OP/silk/debug.c" "$OP/silk/dec_API.c"
        "$OP/silk/decode_core.c" "$OP/silk/decode_frame.c" "$OP/silk/decode_indices.c"
        "$OP/silk/decode_parameters.c" "$OP/silk/decode_pitch.c"
        "$OP/silk/decode_pulses.c" "$OP/silk/decoder_set_fs.c" "$OP/silk/enc_API.c"
        "$OP/silk/encode_indices.c" "$OP/silk/encode_pulses.c" "$OP/silk/gain_quant.c"
        "$OP/silk/init_decoder.c" "$OP/silk/init_encoder.c"
        "$OP/silk/inner_prod_aligned.c" "$OP/silk/interpolate.c"
        "$OP/silk/lin2log.c" "$OP/silk/log2lin.c" "$OP/silk/pitch_est_tables.c"
        "$OP/silk/process_NLSFs.c" "$OP/silk/quant_LTP_gains.c"
        "$OP/silk/resampler.c" "$OP/silk/resampler_down2.c"
        "$OP/silk/resampler_down2_3.c" "$OP/silk/resampler_private_AR2.c"
        "$OP/silk/resampler_private_IIR_FIR.c" "$OP/silk/resampler_private_down_FIR.c"
        "$OP/silk/resampler_private_up2_HQ.c" "$OP/silk/resampler_rom.c"
        "$OP/silk/shell_coder.c" "$OP/silk/sigm_Q15.c" "$OP/silk/sort.c"
        "$OP/silk/stereo_LR_to_MS.c" "$OP/silk/stereo_MS_to_LR.c"
        "$OP/silk/stereo_decode_pred.c" "$OP/silk/stereo_encode_pred.c"
        "$OP/silk/stereo_find_predictor.c" "$OP/silk/stereo_quant_pred.c"
        "$OP/silk/sum_sqr_shift.c" "$OP/silk/table_LSF_cos.c"
        "$OP/silk/tables_LTP.c" "$OP/silk/tables_NLSF_CB_NB_MB.c"
        "$OP/silk/tables_NLSF_CB_WB.c" "$OP/silk/tables_gain.c"
        "$OP/silk/tables_other.c" "$OP/silk/tables_pitch_lag.c"
        "$OP/silk/tables_pulses_per_block.c"
        "$OP/silk/fixed/LTP_analysis_filter_FIX.c"
        "$OP/silk/fixed/LTP_scale_ctrl_FIX.c"
        "$OP/silk/fixed/apply_sine_window_FIX.c"
        "$OP/silk/fixed/autocorr_FIX.c"
        "$OP/silk/fixed/burg_modified_FIX.c"
        "$OP/silk/fixed/corrMatrix_FIX.c"
        "$OP/silk/fixed/encode_frame_FIX.c"
        "$OP/silk/fixed/find_LPC_FIX.c"
        "$OP/silk/fixed/find_LTP_FIX.c"
        "$OP/silk/fixed/find_pitch_lags_FIX.c"
        "$OP/silk/fixed/find_pred_coefs_FIX.c"
        "$OP/silk/fixed/k2a_FIX.c"
        "$OP/silk/fixed/k2a_Q16_FIX.c"
        "$OP/silk/fixed/noise_shape_analysis_FIX.c"
        "$OP/silk/fixed/pitch_analysis_core_FIX.c"
        "$OP/silk/fixed/process_gains_FIX.c"
        "$OP/silk/fixed/regularize_correlations_FIX.c"
        "$OP/silk/fixed/residual_energy16_FIX.c"
        "$OP/silk/fixed/residual_energy_FIX.c"
        "$OP/silk/fixed/schur64_FIX.c"
        "$OP/silk/fixed/schur_FIX.c"
        "$OP/silk/fixed/vector_ops_FIX.c"
        "$OP/silk/fixed/warped_autocorrelation_FIX.c"
        "$OP/src/analysis.c" "$OP/src/extensions.c" "$OP/src/mapping_matrix.c"
        "$OP/src/mlp.c" "$OP/src/mlp_data.c" "$OP/src/opus.c"
        "$OP/src/opus_decoder.c" "$OP/src/opus_encoder.c"
        "$OP/src/repacketizer.c"
        "$SCRIPT_DIR/bench_opus.c"
    )
    run_one_bench opus \
        -I"$OP/include" -I"$OP/celt" -I"$OP/silk" -I"$OP/silk/fixed" -I"$OP" \
        -DOPUS_BUILD -DFIXED_POINT=1 -DUSE_ALLOCA -DVAR_ARRAYS -DHAVE_LRINT -DHAVE_LRINTF \
        -DOPUS_HAVE_RTCD=0 -- \
        "${OPUS_SRCS[@]}"
fi

# 24. ZFP (3D floating-point array compression & decompression: orthogonal block transforms & bit-plane coding)
if want_bench zfp; then
    ZFP="$UP/zfp"
    ZFP_SRCS=(
        "$ZFP/src/bitstream.c" "$ZFP/src/zfp.c"
        "$ZFP/src/decode1i.c" "$ZFP/src/decode1l.c" "$ZFP/src/decode1f.c" "$ZFP/src/decode1d.c"
        "$ZFP/src/encode1i.c" "$ZFP/src/encode1l.c" "$ZFP/src/encode1f.c" "$ZFP/src/encode1d.c"
        "$ZFP/src/decode2i.c" "$ZFP/src/decode2l.c" "$ZFP/src/decode2f.c" "$ZFP/src/decode2d.c"
        "$ZFP/src/encode2i.c" "$ZFP/src/encode2l.c" "$ZFP/src/encode2f.c" "$ZFP/src/encode2d.c"
        "$ZFP/src/decode3i.c" "$ZFP/src/decode3l.c" "$ZFP/src/decode3f.c" "$ZFP/src/decode3d.c"
        "$ZFP/src/encode3i.c" "$ZFP/src/encode3l.c" "$ZFP/src/encode3f.c" "$ZFP/src/encode3d.c"
        "$ZFP/src/decode4i.c" "$ZFP/src/decode4l.c" "$ZFP/src/decode4f.c" "$ZFP/src/decode4d.c"
        "$ZFP/src/encode4i.c" "$ZFP/src/encode4l.c" "$ZFP/src/encode4f.c" "$ZFP/src/encode4d.c"
        "$SCRIPT_DIR/bench_zfp.c"
    )
    run_one_bench zfp \
        -I"$ZFP/include" -I"$ZFP/src" -- \
        "${ZFP_SRCS[@]}"
fi

# 25. B-tree (tidwall/btree.c generic B-tree with comparator function-pointer callbacks)
if want_bench btree; then
    BT="$UP/btree"
    run_one_bench btree \
        -I"$BT" -- \
        "$BT/btree.c" "$SCRIPT_DIR/bench_btree.c"
fi

# 26. PicoSAT (CDCL SAT solver: random 3-SAT, pigeonhole UNSAT, graph K-coloring)
if want_bench picosat; then
    PS="$UP/picosat"
    run_one_bench picosat \
        -I"$PS" -DNDEBUG -- \
        "$PS/picosat.c" "$SCRIPT_DIR/bench_picosat.c"
fi

# 27. PlutoVG (pure C99 2D vector graphics rasterizer: Bezier paths, arcs, gradients, Porter-Duff)
if want_bench plutovg; then
    PVG="$UP/plutovg"
    PLUTOVG_SRCS=(
        "$PVG/source/plutovg-blend.c" "$PVG/source/plutovg-canvas.c"
        "$PVG/source/plutovg-font.c" "$PVG/source/plutovg-matrix.c"
        "$PVG/source/plutovg-paint.c" "$PVG/source/plutovg-path.c"
        "$PVG/source/plutovg-rasterize.c" "$PVG/source/plutovg-surface.c"
        "$PVG/source/plutovg-ft-math.c" "$PVG/source/plutovg-ft-raster.c"
        "$PVG/source/plutovg-ft-stroker.c"
        "$SCRIPT_DIR/bench_plutovg.c"
    )
    run_one_bench plutovg \
        -I"$PVG/include" -I"$PVG/source" -DPLUTOVG_BUILD -DPLUTOVG_BUILD_STATIC -DSTBI_NO_SIMD -- \
        "${PLUTOVG_SRCS[@]}"
fi

# 28. dr_mp3 (pure portable C MPEG-1 Layer III MP3 decoder: Huffman, IMDCT, polyphase filterbank)
if want_bench dr_mp3; then
    MP3="$UP/dr_mp3"
    run_one_bench dr_mp3 \
        -I"$MP3" -- \
        "$SCRIPT_DIR/bench_dr_mp3.c"
fi

"$STATS_REPORT" mainframe "$OUT_TSV" clang
echo ""
echo "Results written to: $OUT_TSV"
