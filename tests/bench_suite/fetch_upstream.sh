#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Fetches and caches pinned upstream permissive C, Fortran 77, Ada 83,
# Modula-2, and Algol 68 benchmark libraries into tests/bench_suite/.upstream/ (gitignored).
#
# Usage:
#   ./tests/bench_suite/fetch_upstream.sh [all|c|f77|ada|m2|a68]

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

fetch_txz() {
    local name="$1"
    local url="$2"
    local dst="$UP/$name"
    if [ -d "$dst" ] && [ -f "$dst/.fetched" ]; then
        return 0
    fi
    echo "[fetch] $name <- $url"
    rm -rf "$dst" "$dst.tmp"
    mkdir -p "$dst.tmp"
    curl -fsSL "$url" | tar -xJ -C "$dst.tmp" --strip-components=1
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
    fetch_tgz "libbf"      "https://bellard.org/libbf/libbf-2025-06-03.tar.gz"
    fetch_tgz "stb"        "https://github.com/nothings/stb/archive/21866938dc8288aec83f31bb02e655a0d3847cd7.tar.gz"
    fetch_tgz "brotli"     "https://github.com/google/brotli/archive/refs/tags/v1.1.0.tar.gz"
    fetch_tgz "libpng"     "https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.44.tar.gz"
    fetch_tgz "bearssl"    "https://bearssl.org/bearssl-0.6.tar.gz"
    fetch_tgz "cmark"      "https://github.com/commonmark/cmark/archive/refs/tags/0.31.1.tar.gz"
    fetch_tgz "libyaml"    "https://github.com/yaml/libyaml/releases/download/0.2.5/yaml-0.2.5.tar.gz"
    fetch_txz "duktape"    "https://duktape.org/duktape-2.7.0.tar.xz"
    fetch_tgz "qhull"      "https://github.com/qhull/qhull/archive/refs/tags/v8.0.2.tar.gz"
    fetch_tgz "opus"       "https://github.com/xiph/opus/releases/download/v1.5.2/opus-1.5.2.tar.gz"
    fetch_tgz "zfp"        "https://github.com/LLNL/zfp/archive/refs/tags/1.0.1.tar.gz"
    fetch_tgz "btree"      "https://github.com/tidwall/btree.c/archive/refs/tags/v0.6.4.tar.gz"
    fetch_tgz "picosat"    "https://fmv.jku.at/picosat/picosat-965.tar.gz"
    fetch_tgz "plutovg"    "https://github.com/sammycage/plutovg/archive/refs/tags/v1.0.0.tar.gz"
    fetch_netlib_files "dr_mp3" \
        "https://raw.githubusercontent.com/mackron/dr_libs/dfbebc36e7a17a0f9511798c1bd77d96f0e74413" \
        LICENSE dr_mp3.h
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

    # Netlib ODEPACK (LLNL Alan Hindmarsh DLSODE stiff BDF/Adams ODE solver)
    fetch_netlib_files "netlib_odepack" "https://netlib.org/odepack" \
        opkdmain.f opkda1.f opkda2.f

    # Netlib FISHPACK (NCAR Swarztrauber & Sweet direct elliptic 2D & 3D PDE solvers)
    fetch_netlib_files "netlib_fishpack" "https://netlib.org/fishpack" \
        hwscrt.f genbun.f poisd2.f poisn2.f poisp2.f cosgen.f merge.f tri3.f trix.f \
        pimach.f epmach.f store.f
    fetch_netlib_files "netlib_fishpack3d" "https://netlib.org/fishpack" \
        hw3crt.f pois3d.f pos3d1.f
    fetch_netlib_files "netlib_fftpack_sc" "https://netlib.org/fftpack" \
        sint.f sinti.f cost.f costi.f sinqf.f sinqb.f sinqi.f cosqf.f cosqb.f cosqi.f

    # Netlib LINPACK Cholesky & QR (F77 double precision)
    fetch_netlib_files "netlib_linpack_qr" "https://netlib.org/linpack" \
        dpofa.f dposl.f dqrdc.f dqrsl.f

    # Netlib LAPACK blocked Cholesky & LU + Level-3 BLAS helpers
    fetch_netlib_files "netlib_blas_l3" "https://netlib.org/blas" \
        dsyrk.f dtrmm.f dger.f dtrsv.f
    fetch_netlib_files "netlib_lapack" "https://netlib.org/lapack/double" \
        dpotrf.f dpotf2.f dpotrs.f dgetrf.f dgetf2.f dgetrs.f dlaswp.f
    fetch_netlib_files "netlib_lapack_util" "https://netlib.org/lapack/util" \
        ilaenv.f ieeeck.f iparmq.f

    # Netlib EISPACK (Golub-Reinsch SVD + unsymmetric QR eigensolver)
    fetch_netlib_files "netlib_eispack_full" "https://netlib.org/eispack" \
        svd.f balanc.f elmhes.f eltran.f hqr2.f balbak.f cdiv.f

    # Netlib L-BFGS (Jorge Nocedal large-scale limited-memory BFGS optimizer)
    if [ ! -f "$UP/netlib_lbfgs/.fetched" ]; then
        echo "[fetch] netlib_lbfgs <- https://netlib.org/opt/lbfgs_um.shar"
        rm -rf "$UP/netlib_lbfgs" "$UP/netlib_lbfgs.tmp"
        mkdir -p "$UP/netlib_lbfgs.tmp"
        curl -fsSL "https://netlib.org/opt/lbfgs_um.shar" | \
            awk "/<<'EOF lbfgs\.f'/{f=1;next} /^EOF lbfgs\.f\$/{f=0} f{print substr(\$0,2)}" \
            > "$UP/netlib_lbfgs.tmp/lbfgs.f"
        touch "$UP/netlib_lbfgs.tmp/.fetched"
        mv "$UP/netlib_lbfgs.tmp" "$UP/netlib_lbfgs"
    fi

    # Netlib SLATEC FNLIB (Wayne Fullerton double-precision special functions)
    fetch_netlib_files "netlib_slatec_fn" "https://netlib.org/slatec/fnlib" \
        dbesj0.f dbesj1.f dbesy0.f dbesy1.f d9b0mp.f d9b1mp.f dcsevl.f initds.f \
        dgamma.f d9lgmc.f dgamlm.f dlgams.f dlngam.f derf.f derfc.f dai.f d9aimp.f daie.f

    # Netlib single-precision LINPACK + Level-1 BLAS (for bare-metal MCU embedded_frontends)
    fetch_netlib_files "netlib_linpack_s" "https://netlib.org/linpack" \
        sgefa.f sgesl.f
    fetch_netlib_files "netlib_blas_s" "https://netlib.org/blas" \
        saxpy.f sdot.f sscal.f isamax.f
fi

if [ "$MODE" = "all" ] || [ "$MODE" = "ada" ]; then
    # Public Ada Library / ASE2 permissive-licensed Ada 83 libraries
    fetch_zip "ada_dlist"    "http://archive.adaic.com/ase/ase02_02/comps/dlist/dlist.zip"
    fetch_zip "ada_stab"     "http://archive.adaic.com/ase/ase02_02/comps/stab/stab1.zip"
    fetch_zip "ada_kalle"    "http://archive.adaic.com/ase/ase02_02/comps/kalle/kalle.zip"
    fetch_zip "ada_nwg1"     "http://archive.adaic.com/ase/ase02_02/comps/nwg/nwg1/nwg.zip"
    fetch_zip "ada_codywait" "http://archive.adaic.com/ase/ase02_02/comps/codywait/codywait.zip"
    fetch_zip "ada_sortarry" "http://archive.adaic.com/ase/ase02_02/comps/sortarry/sortarry.zip"
    fetch_zip "ada_search"   "http://archive.adaic.com/ase/ase02_02/comps/search/search.zip"
    fetch_zip "ada_vstring"  "http://archive.adaic.com/ase/ase02_02/comps/vstring/vstring.zip"
    fetch_zip "ada_lparse"   "http://archive.adaic.com/ase/ase02_02/comps/lparse/lparse.zip"
    fetch_zip "ada_gset"     "http://archive.adaic.com/ase/ase02_02/comps/gset/gset.zip"
    fetch_zip "ada_occ"      "http://archive.adaic.com/ase/ase02_02/comps/occ/occ.zip"
    fetch_zip "ada_fft"      "http://archive.adaic.com/ase/ase02_02/comps/fft/ada_fft.zip"
    fetch_zip "ada_matrix"   "http://archive.adaic.com/ase/ase02_02/comps/matrix/matrix.zip"
fi

if [ "$MODE" = "all" ] || [ "$MODE" = "m2" ]; then
    # GMD Karlsruhe Cocktail Compiler Construction Toolbox (Apache-2.0, PIM Modula-2)
    fetch_netlib_files "m2_cocktail" \
        "https://raw.githubusercontent.com/cocolab8/cocktail-src/master/reuse/src" \
        Sort.md Sort.mi Lists.md Lists.mi Sets.md Sets.mi Relation.md Relation.mi
    fetch_netlib_files "m2_cocktail_extra" \
        "https://raw.githubusercontent.com/cocolab8/cocktail-src/master/reuse/src" \
        General.md General.mi DynArray.md DynArray.mi StringM.md StringM.mi Idents.md Idents.mi

    # Vrije Universiteit Amsterdam Compiler Kit (ACK) Modula-2 Library (BSD-3-Clause)
    fetch_netlib_files "m2_ack" \
        "https://raw.githubusercontent.com/davidgiven/ack/master/lang/m2/libm2" \
        Mathlib.def Mathlib.mod Strings.def Strings.mod Conversions.def Conversions.mod
fi

if [ "$MODE" = "all" ] || [ "$MODE" = "a68" ]; then
    # UK Defence Research Agency (DRA) Malvern Algol 68RS ctrans compiler & prelude
    # (Crown Copyright 1984-1994, permissive LICENCE-DRA; strictly excludes GPL examples/qad)
    fetch_netlib_files "a68_dra_lic" \
        "https://raw.githubusercontent.com/sdolim/algol68toc/master" \
        LICENCE-DRA
    fetch_netlib_files "a68_dra_prel" \
        "https://raw.githubusercontent.com/sdolim/algol68toc/master/liba68prel" \
        strops.a68 options.a68 messageproc.a68 osmessages.a68 iomessages.a68 \
        iobasics.a68 putstrings.a68 commandsyntax.a68 commandreader.a68
    fetch_netlib_files "a68_dra_src" \
        "https://raw.githubusercontent.com/sdolim/algol68toc/master/src" \
        incinstallation.a68 incmode.a68 incenviron.a68 centities.a68 incvalue.a68 \
        lookup.a68 denotations.a68 modes.a68
fi

if [ "$MODE" = "all" ] || [ "$MODE" = "emb_c" ]; then
    # Freestanding, zero-heap, permissive-licensed embedded MCU C libraries
    # 1. heatshrink (v0.4.1, ISC - embedded LZSS streaming compressor/decompressor)
    fetch_netlib_files "emb_heatshrink" \
        "https://raw.githubusercontent.com/atomicobject/heatshrink/v0.4.1" \
        LICENSE heatshrink_common.h heatshrink_config.h heatshrink_encoder.h \
        heatshrink_encoder.c heatshrink_decoder.h heatshrink_decoder.c

    # 2. Ascon-AEAD128 + Ascon-Hash256 (ascon-c, CC0-1.0 - NIST SP 800-232 lightweight MCU crypto)
    fetch_netlib_files "emb_ascon_aead" \
        "https://raw.githubusercontent.com/ascon/ascon-c/main/crypto_aead/asconaead128/ref" \
        api.h ascon.h constants.h permutations.h round.h word.h printstate.h aead.c
    fetch_netlib_files "emb_ascon_hash" \
        "https://raw.githubusercontent.com/ascon/ascon-c/main/crypto_hash/asconhash256/ref" \
        api.h ascon.h constants.h permutations.h round.h word.h printstate.h hash.c

    # 3. jsmn (v1.1.0, MIT - single-header zero-malloc embedded JSON tokenizer)
    fetch_netlib_files "emb_jsmn" \
        "https://raw.githubusercontent.com/zserge/jsmn/v1.1.0" \
        LICENSE jsmn.h

    # 4. nanopb (0.4.9, zlib - zero-malloc embedded Protocol Buffers C library)
    fetch_netlib_files "emb_nanopb" \
        "https://raw.githubusercontent.com/nanopb/nanopb/0.4.9" \
        LICENSE.txt pb.h pb_common.h pb_common.c pb_encode.h pb_encode.c pb_decode.h pb_decode.c

    # 5. libfixmath (MIT - freestanding Q16.16 fixed-point math library)
    fetch_netlib_files "emb_libfixmath" \
        "https://raw.githubusercontent.com/PetteriAimonen/libfixmath/master/libfixmath" \
        fix16.h fix16.c fix16_sqrt.c fix16_trig.c fix16_trig_sin_lut.h fix16_exp.c \
        uint32.h uint32.c int64.h fract32.h fixmath.h

    # 6. tiny-AES-c (v1.0.0, Unlicense - freestanding embedded AES-128 CBC/CTR)
    fetch_netlib_files "emb_tiny_aes" \
        "https://raw.githubusercontent.com/kokke/tiny-AES-c/v1.0.0" \
        unlicense.txt aes.h aes.c

    # 7. ChaN TJpgDec (R0.03, permissive BSD-1-clause - zero-heap MCU JPEG IDCT + Huffman decoder)
    fetch_zip "emb_tjpgdec" "https://elm-chan.org/fsw/tjpgd/arc/tjpgd3.zip"

    # 8. QOI (phoboslab/qoi, MIT - single-header lossless pixel codec)
    fetch_netlib_files "emb_qoi" \
        "https://raw.githubusercontent.com/phoboslab/qoi/ffb2d2cb74a1de60819b21b939f7209aa53e91c1" \
        LICENSE qoi.h
fi

echo "[fetch] All requested upstream sources ready in $UP"
