#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Fetches and caches pinned upstream permissive C & Fortran 77 benchmark libraries
# into tests/bench_suite/.upstream/ (gitignored).
#
# Usage:
#   ./tests/bench_suite/fetch_upstream.sh [all|c|f77]

set -euo pipefail

SUITE_DIR="$(cd "$(dirname "$0")" && pwd)"
UP="$SUITE_DIR/.upstream"
MODE="${1:-all}"
mkdir -p "$UP"

fetch_tgz() {
    local name="$1"
    local url="$2"
    local dst="$UP/$name"
    if [ -d "$dst" ] && [ -f "$dst/.fetched" ]; then
        return 0
    fi
    echo "[fetch] $name <- $url"
    rm -rf "$dst" "$dst.tmp"
    mkdir -p "$dst.tmp"
    curl -fsSL "$url" | tar -xz -C "$dst.tmp" --strip-components=1
    touch "$dst.tmp/.fetched"
    mv "$dst.tmp" "$dst"
}

fetch_zip() {
    local name="$1"
    local url="$2"
    local dst="$UP/$name"
    if [ -d "$dst" ] && [ -f "$dst/.fetched" ]; then
        return 0
    fi
    echo "[fetch] $name <- $url"
    rm -rf "$dst" "$dst.tmp" "$dst.zip"
    mkdir -p "$dst.tmp"
    curl -fsSL "$url" -o "$dst.zip"
    unzip -q "$dst.zip" -d "$dst.tmp"
    rm -f "$dst.zip"
    # Flatten single top-level directory if present
    local sub
    sub="$(find "$dst.tmp" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
    if [ -n "$sub" ] && [ "$(find "$dst.tmp" -mindepth 1 -maxdepth 1 | wc -l | tr -d ' ')" = "1" ]; then
        mv "$sub"/* "$dst.tmp"/
        rmdir "$sub"
    fi
    touch "$dst.tmp/.fetched"
    mv "$dst.tmp" "$dst"
}

fetch_netlib_files() {
    local dir="$1"
    local base_url="$2"
    shift 2
    local dst="$UP/$dir"
    if [ -d "$dst" ] && [ -f "$dst/.fetched" ]; then
        return 0
    fi
    echo "[fetch] $dir <- $base_url ($# files)"
    rm -rf "$dst" "$dst.tmp"
    mkdir -p "$dst.tmp"
    for f in "$@"; do
        curl -fsSL "${base_url}/${f}" -o "$dst.tmp/$f"
    done
    touch "$dst.tmp/.fetched"
    mv "$dst.tmp" "$dst"
}

if [ "$MODE" = "all" ] || [ "$MODE" = "c" ]; then
    fetch_tgz "zlib"       "https://github.com/madler/zlib/archive/refs/tags/v1.3.1.tar.gz"
    fetch_tgz "lz4"        "https://github.com/lz4/lz4/archive/refs/tags/v1.10.0.tar.gz"
    fetch_tgz "lua"        "https://www.lua.org/ftp/lua-5.4.7.tar.gz"
    fetch_tgz "monocypher" "https://github.com/LoupVaillant/Monocypher/archive/refs/tags/4.0.2.tar.gz"
    fetch_tgz "libxml2"    "https://github.com/GNOME/libxml2/archive/refs/tags/v2.12.9.tar.gz"
    fetch_tgz "yyjson"     "https://github.com/ibireme/yyjson/archive/refs/tags/0.10.0.tar.gz"
    fetch_tgz "xxhash"     "https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.2.tar.gz"
    fetch_tgz "kissfft"    "https://github.com/mborgerding/kissfft/archive/refs/tags/131.1.0.tar.gz"
    fetch_zip "sqlite3"    "https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip"
    fetch_tgz "bzip2"      "https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz"
    fetch_tgz "zstd"       "https://github.com/facebook/zstd/releases/download/v1.5.6/zstd-1.5.6.tar.gz"
    fetch_tgz "pcre2"      "https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.44/pcre2-10.44.tar.gz"
    fetch_tgz "libtommath" "https://github.com/libtom/libtommath/archive/refs/tags/v1.3.0.tar.gz"
    fetch_tgz "stb"        "https://github.com/nothings/stb/archive/21866938dc8288aec83f31bb02e655a0d3847cd7.tar.gz"
fi

if [ "$MODE" = "all" ] || [ "$MODE" = "f77" ]; then
    # Netlib Reference BLAS (F77)
    fetch_netlib_files "netlib_blas" "https://netlib.org/blas" \
        dgemm.f sgemm.f dgemv.f dtrsm.f daxpy.f ddot.f dscal.f dswap.f idamax.f lsame.f xerbla.f

    # Netlib LINPACK (F77) + EISPACK (F77)
    fetch_netlib_files "netlib_linpack" "https://netlib.org/linpack" \
        dgefa.f dgesl.f
    fetch_netlib_files "netlib_eispack" "https://netlib.org/eispack" \
        tql2.f pythag.f

    # Netlib FFTPACK (F77 double-precision / single-precision)
    fetch_netlib_files "netlib_fftpack" "https://netlib.org/fftpack" \
        cffti.f cffti1.f cfftf.f cfftf1.f cfftb.f cfftb1.f \
        passf.f passf2.f passf3.f passf4.f passf5.f \
        passb.f passb2.f passb3.f passb4.f passb5.f \
        rffti.f rffti1.f rfftf.f rfftf1.f rfftb.f rfftb1.f \
        radf2.f radf3.f radf4.f radf5.f radfg.f \
        radb2.f radb3.f radb4.f radb5.f radbg.f

    # Netlib MINPACK (F77 double precision)
    fetch_netlib_files "netlib_minpack" "https://netlib.org/minpack" \
        lmdif1.f lmdif.f lmpar.f qrfac.f qrsolv.f fdjac2.f enorm.f dpmpar.f

    # Netlib QUADPACK (F77 double-precision adaptive Gauss-Kronrod quadrature)
    fetch_netlib_files "netlib_quadpack" "https://netlib.org/quadpack" \
        dqags.f dqagse.f dqk21.f dqelg.f dqpsrt.f

    # Netlib ODE (F77 Shampine & Watts Runge-Kutta-Fehlberg 4(5))
    fetch_netlib_files "netlib_ode" "https://netlib.org/ode" \
        rkf45.f

    # Netlib Dierckx FITPACK (F77 B-spline curve fitting & evaluation)
    fetch_netlib_files "netlib_dierckx" "https://netlib.org/dierckx" \
        curfit.f fpcurf.f splev.f fpbspl.f fpback.f fpgivs.f fprota.f fpdisc.f fpknot.f fprati.f fpchec.f
fi

echo "[fetch] All requested upstream sources ready in $UP"
