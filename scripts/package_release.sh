#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Build and package standalone self-hosted (-O3) PIRC release tarballs containing:
#   bin/   : pirc, pirld, pirboot, cc-pir, f77-pir, ada-pir, m2-pir, o7-pir, p5-pir, a68-pir, pl1-pir, basic-pir, cobol-pir
#   lib/   : cc-pir headers, f77-pir runtime, ada-pir DIANA/runtime/RTL,
#            m2-pir & o7-pir stdlibs, p5-pir tools/runtime, a68-pir stdlib/runtime,
#            pl1-pir, basic-pir, and cobol-pir runtimes
#   runtime/, docs/, LICENSE, README.md
#
# Usage:
#   scripts/package_release.sh <macos-arm64|linux-x64> <version> <release_dir>
set -eu

MODE="${1:?usage: package_release.sh <macos-arm64|linux-x64> <version> <release_dir>}"
VERSION="${2:?missing version}"
mkdir -p "${3:?missing release_dir}"
RELEASE_DIR="$(cd "$3" && pwd)"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PIRC_HOST="$ROOT/build/pirc"
PIRLD_HOST="$ROOT/build/pirld"
PIRBOOT_HOST="$ROOT/build/pirboot"
CLANG="${RELEASE_CLANG:-clang}"
OPT="${OPT:--O3}"
SLIM_INC="$ROOT/frontends/cc-pir/slimcc_headers/include"

abs_path() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s/%s\n' "$ROOT" "$1" ;;
    esac
}

make_elf_archive() {
    _out="$1"
    shift
    rm -f "$_out"
    if command -v llvm-ar >/dev/null 2>&1; then
        llvm-ar rcs "$_out" "$@"
    elif [ "$(uname -s)" != "Darwin" ]; then
        ar rcs "$_out" "$@"
    else
        ar rcS "$_out" "$@"
    fi
}

stage_common_docs() {
    _stage="$1"
    mkdir -p "$_stage/bin" "$_stage/runtime" "$_stage/docs"
    cp "$ROOT"/runtime/*.c "$ROOT"/runtime/*.h "$ROOT"/runtime/*.S \
       "$ROOT"/runtime/*.inc "$ROOT"/runtime/*.pir "$ROOT"/runtime/*.ld "$_stage/runtime/"
    cp "$ROOT"/docs/*.md "$_stage/docs/"
    cp "$ROOT/LICENSE" "$ROOT/README.md" "$_stage/"
}

package_tarball_named() {
    _pkg="$1"
    _stage="$2"
    _archive="$RELEASE_DIR/${_pkg}.tar.gz"
    rm -f "$_archive"
    COPYFILE_DISABLE=1 tar -czf "$_archive" -C "$RELEASE_DIR" "$_pkg"
    rm -rf "$_stage"
    echo "[release] Packaged $_archive"
}

package_core_tarball() {
    _triple="$1"
    _pirc="$2"
    _pirld="$3"
    _pirboot="$4"
    _pkg="pirc-${VERSION}-${_triple}"
    _stage="$RELEASE_DIR/$_pkg"
    rm -rf "$_stage"
    stage_common_docs "$_stage"
    cp "$_pirc" "$_pirld" "$_pirboot" "$_stage/bin/"
    chmod 755 "$_stage/bin/"*
    package_tarball_named "$_pkg" "$_stage"
}

if [ "$MODE" = "macos-arm64" ]; then
    TRIPLE="aarch64-apple-darwin"
    SAFE_TRIPLE="aarch64_apple_darwin"
    PKG="pirc-${VERSION}-full-${TRIPLE}"
    STAGE="$RELEASE_DIR/$PKG"
    MACOS_BIN="$RELEASE_DIR/bin-macos-arm64"
    WORK="$RELEASE_DIR/work-frontends-macos-arm64"

    HOST_OS="$(uname -s)"
    HOST_ARCH="$(uname -m)"
    if [ "$HOST_OS" != "Darwin" ] || [ "$HOST_ARCH" != "arm64" ]; then
        echo "ERROR: release-macos-arm64 with bundled adapted frontends must run on Apple Silicon macOS (got $HOST_OS/$HOST_ARCH)" >&2
        exit 1
    fi

    PIRC_SELF="$MACOS_BIN/pirc"
    PIRLD_SELF="$MACOS_BIN/pirld"
    PIRBOOT_SELF="$MACOS_BIN/pirboot"
    CC_PIR_SELF="$MACOS_BIN/cc-pir"
    F77_PIR_SELF="$MACOS_BIN/f77-pir"

    rm -rf "$STAGE" "$WORK"
    mkdir -p "$WORK"

    # 1. Core backend-only tarball (Stage-2 self-hosted at -O3)
    package_core_tarball "$TRIPLE" "$PIRC_SELF" "$PIRLD_SELF" "$PIRBOOT_SELF"

    stage_common_docs "$STAGE"
    mkdir -p "$STAGE/lib/cc-pir"
    cp -R "$ROOT/frontends/cc-pir/slimcc_headers" "$STAGE/lib/cc-pir/"

    # Ensure host bootstrap compilers for self-hosted frontends exist (built via self-hosted pirc/pirboot)
    echo "[release] Ensuring host ada-pir, m2-pir, o7-pir, p5-pir, a68-pir, pl1-pir exist for self-hosted $OPT emission..."
    "${MAKE:-make}" -C "$ROOT" PIRC="$PIRC_SELF" PIRBOOT="$PIRBOOT_SELF" ada-pir m2-pir o7-pir p5-pir a68-pir pl1-pir

    # Copy Stage-2 self-hosted core + cc-pir + f77-pir + ada-pir driver
    cp "$PIRC_SELF" "$PIRLD_SELF" "$PIRBOOT_SELF" \
       "$CC_PIR_SELF" "$F77_PIR_SELF" \
       "$ROOT/frontends/ada-pir/ada-pir" \
       "$STAGE/bin/"
    chmod 755 "$STAGE/bin/"*

    # Shared macOS ARM64 PIR runtime + POSIX PAL objects
    # (pir_rt.c contains top-level __asm__ EH trampolines -> cc $OPT; pir_os_posix.c -> self-hosted cc-pir $OPT)
    RT_W="$WORK/rt"
    mkdir -p "$RT_W"
    cc -std=c99 -D_XOPEN_SOURCE=700 $OPT -c "$ROOT/runtime/pir_rt.c" -o "$RT_W/pir_rt.o"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT -D_XOPEN_SOURCE=700 \
        -c "$ROOT/runtime/pir_os_posix.c" -o "$RT_W/pir_os.o"

    # ---- 0. Build macOS ARM64 f77-pir runtime (libf77rt.a) at $OPT ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 f77-pir runtime..."
    F77_W="$WORK/f77"
    mkdir -p "$F77_W" "$STAGE/lib/f77-pir/runtime"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT -I"$ROOT/runtime" \
        -c "$ROOT/frontends/f77-pir/runtime/f77_pir_rt.c" -o "$F77_W/f77_pir_rt.o"
    ar rcs "$STAGE/lib/f77-pir/libf77rt.a" \
        "$F77_W/f77_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o"
    cp "$ROOT/frontends/f77-pir/runtime/f77_pir_rt.c" "$STAGE/lib/f77-pir/runtime/"

    # ---- 1. Build self-hosted ($OPT) macOS ARM64 m2-pir + stdlib ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 m2-pir + stdlib..."
    M2_W="$WORK/m2"
    mkdir -p "$M2_W/sbm" "$M2_W/pir" "$M2_W/obj" "$M2_W/std_sbm" "$M2_W/std_pir" "$M2_W/std_obj"
    M2_HOST="$ROOT/frontends/m2-pir/bin/m2-pir"
    M2_DIR="$ROOT/frontends/m2-pir"
    M2_STD_DEFS="stdlib/M2RT.DEF stdlib/System.DEF stdlib/Storage.DEF stdlib/Terminal.DEF stdlib/InOut.DEF stdlib/RealInOut.DEF stdlib/FileSystem.DEF stdlib/FileUtil.DEF stdlib/Args.DEF"
    M2_STD_MODS="stdlib/System.MOD stdlib/Storage.MOD stdlib/Terminal.MOD stdlib/InOut.MOD stdlib/RealInOut.MOD stdlib/FileSystem.MOD stdlib/FileUtil.MOD stdlib/Args.MOD"
    M2_COMP_DEFS="src/M2DA.DEF src/M2SA.DEF src/M2TA.DEF src/M2LA.DEF src/M2RA.DEF src/M2HA.DEF src/M2EA.DEF src/M2CA.DEF"
    M2_COMP_MODS="src/M2DA.MOD src/M2SA.MOD src/M2TA.MOD src/M2LA.MOD src/M2RA.MOD src/M2HA.MOD src/M2EA.MOD src/M2CA.MOD src/M2Pir.MOD"

    ( cd "$M2_DIR" && \
      for f in $M2_STD_DEFS $M2_COMP_DEFS; do
          "$M2_HOST" --target="$TRIPLE" -I "$M2_W/sbm" --out-dir "$M2_W/sbm" "$f"
      done && \
      for f in $M2_STD_MODS $M2_COMP_MODS; do
          base="$(basename "$f" .MOD)"
          "$M2_HOST" --target="$TRIPLE" -I "$M2_W/sbm" -o "$M2_W/pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$M2_W/pir/$base.pir" -o "$M2_W/obj/$base.o"
      done )
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT \
        -c "$M2_DIR/runtime/m2_pir_rt.c" -o "$M2_W/m2_pir_rt.o"
    cc "$M2_W"/obj/*.o "$M2_W/m2_pir_rt.o" "$RT_W/pir_os.o" "$RT_W/pir_rt.o" -lm -lpthread -o "$STAGE/bin/m2-pir"

    ( cd "$M2_DIR" && \
      for f in $M2_STD_DEFS; do
          "$M2_HOST" --target="$TRIPLE" -I "$M2_W/std_sbm" --out-dir "$M2_W/std_sbm" "$f"
      done && \
      for f in $M2_STD_MODS; do
          base="$(basename "$f" .MOD)"
          "$M2_HOST" --target="$TRIPLE" -I "$M2_W/std_sbm" -o "$M2_W/std_pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$M2_W/std_pir/$base.pir" -o "$M2_W/std_obj/$base.o"
      done )
    mkdir -p "$STAGE/lib/m2-pir/sbm" "$STAGE/lib/m2-pir/runtime"
    cp "$M2_W/std_sbm/"*.SBM "$STAGE/lib/m2-pir/sbm/"
    ar rcs "$STAGE/lib/m2-pir/libm2stdlib.a" \
        "$M2_W"/std_obj/*.o "$M2_W/m2_pir_rt.o" "$RT_W/pir_os.o" "$RT_W/pir_rt.o"
    cp "$M2_DIR/runtime/m2_pir_rt.c" "$STAGE/lib/m2-pir/runtime/"

    # ---- 2. Build self-hosted ($OPT) macOS ARM64 o7-pir + stdlib ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 o7-pir + stdlib..."
    OR_W="$WORK/o7"
    mkdir -p "$OR_W/smb" "$OR_W/pir" "$OR_W/obj" "$OR_W/std_smb" "$OR_W/std_pir" "$OR_W/std_obj"
    OR_HOST="$ROOT/frontends/o7-pir/bin/o7-pir"
    OR_DIR="$ROOT/frontends/o7-pir"
    OR_STD_CODE="stdlib/Args.Mod stdlib/Files.Mod stdlib/Texts.Mod stdlib/Oberon.Mod stdlib/Out.Mod stdlib/In.Mod stdlib/Strings.Mod stdlib/Math.Mod"
    OR_COMP_LIB="src/ORS.Mod src/ORB.Mod src/ORL.Mod src/ORG.Mod src/ORP.Mod"

    ( cd "$OR_DIR" && \
      "$OR_HOST" --target="$TRIPLE" -I "$OR_W/smb" --out-dir "$OR_W/smb" --sym-only stdlib/ORRT.Mod && \
      for f in $OR_STD_CODE $OR_COMP_LIB; do
          base="$(basename "$f" .Mod)"
          "$OR_HOST" --target="$TRIPLE" -I "$OR_W/smb" --out-dir "$OR_W/smb" -o "$OR_W/pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$OR_W/pir/$base.pir" -o "$OR_W/obj/$base.o"
      done && \
      "$OR_HOST" --target="$TRIPLE" -I "$OR_W/smb" --out-dir "$OR_W/smb" --main -o "$OR_W/pir/ORPir.pir" src/ORPir.Mod && \
      "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$OR_W/pir/ORPir.pir" -o "$OR_W/obj/ORPir.o" )
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT \
        -c "$OR_DIR/runtime/or_pir_rt.c" -o "$OR_W/or_pir_rt.o"
    cc "$OR_W"/obj/*.o "$OR_W/or_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/bin/o7-pir"

    ( cd "$OR_DIR" && \
      "$OR_HOST" --target="$TRIPLE" -I "$OR_W/std_smb" --out-dir "$OR_W/std_smb" --sym-only stdlib/ORRT.Mod && \
      for f in $OR_STD_CODE; do
          base="$(basename "$f" .Mod)"
          "$OR_HOST" --target="$TRIPLE" -I "$OR_W/std_smb" --out-dir "$OR_W/std_smb" -o "$OR_W/std_pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$OR_W/std_pir/$base.pir" -o "$OR_W/std_obj/$base.o"
      done )
    mkdir -p "$STAGE/lib/o7-pir/smb" "$STAGE/lib/o7-pir/runtime"
    cp "$OR_W/std_smb/"*.smb "$STAGE/lib/o7-pir/smb/"
    ar rcs "$STAGE/lib/o7-pir/libo7stdlib.a" \
        "$OR_W"/std_obj/*.o "$OR_W/or_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o"
    cp "$OR_DIR/runtime/or_pir_rt.c" "$STAGE/lib/o7-pir/runtime/"

    # ---- 2b. Build self-hosted ($OPT) macOS ARM64 p5-pir + pcom + p5_to_pir + libp5rt.a ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 p5-pir + pcom + p5_to_pir + runtime..."
    P5_W="$WORK/p5"
    mkdir -p "$P5_W"
    P5_DIR="$ROOT/frontends/p5-pir"
    P5_HOST="$P5_DIR/bin/p5-pir"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT -D_POSIX_C_SOURCE=200809L \
        -c "$P5_DIR/src/p5_driver.c" -o "$P5_W/p5_driver.o"
    cc "$P5_W/p5_driver.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/bin/p5-pir"

    "$P5_HOST" --pirc="$PIRC_SELF" --target="$TRIPLE" -o "$P5_W/pcom.pir" "$P5_DIR/build/stage2/pcom_pp.pas"
    "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$P5_W/pcom.pir" -o "$P5_W/pcom.o"
    "$P5_HOST" --pirc="$PIRC_SELF" --target="$TRIPLE" -o "$P5_W/p5_to_pir.pir" "$P5_DIR/build/stage2/p5_to_pir_pp.pas"
    "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$P5_W/p5_to_pir.pir" -o "$P5_W/p5_to_pir.o"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT \
        -c "$P5_DIR/runtime/p5_pir_rt.c" -o "$P5_W/p5_pir_rt.o"
    mkdir -p "$STAGE/lib/p5-pir/bin" "$STAGE/lib/p5-pir/runtime"
    cc "$P5_W/pcom.o" "$P5_W/p5_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/lib/p5-pir/bin/pcom"
    cc "$P5_W/p5_to_pir.o" "$P5_W/p5_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/lib/p5-pir/bin/p5_to_pir"
    chmod 755 "$STAGE/lib/p5-pir/bin/pcom" "$STAGE/lib/p5-pir/bin/p5_to_pir"
    ar rcs "$STAGE/lib/p5-pir/libp5rt.a" \
        "$P5_W/p5_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o"
    cp "$P5_DIR/runtime/p5_pir_rt.c" "$STAGE/lib/p5-pir/runtime/"

    # ---- 2c. Build self-hosted ($OPT) macOS ARM64 a68-pir + stdlib + liba68rt.a ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 a68-pir + stdlib + runtime..."
    A68_W="$WORK/a68"
    mkdir -p "$A68_W"
    A68_DIR="$ROOT/frontends/a68-pir"
    A68_HOST="$A68_DIR/bin/a68-pir"
    PIRC="$PIRC_SELF" "$A68_HOST" --target="$TRIPLE" --out-dir "$A68_W" "$A68_DIR/src/rscompiler.a68" -o "$A68_W/rscompiler.pir"
    "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$A68_W/rscompiler.pir" -o "$A68_W/rscompiler.o"
    PIRC="$PIRC_SELF" "$A68_HOST" --target="$TRIPLE" -I "$A68_W" "$A68_DIR/src/a68_pir.a68" -o "$A68_W/a68_pir.pir"
    "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$A68_W/a68_pir.pir" -o "$A68_W/a68_pir.o"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT \
        -c "$A68_DIR/runtime/a68_pir_rt.c" -o "$A68_W/a68_pir_rt.o"
    cc "$A68_W/rscompiler.o" "$A68_W/a68_pir.o" "$A68_W/a68_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/bin/a68-pir"

    mkdir -p "$STAGE/lib/a68-pir/stdlib" "$STAGE/lib/a68-pir/runtime"
    PIRC="$PIRC_SELF" "$A68_HOST" --target="$TRIPLE" --out-dir "$STAGE/lib/a68-pir/stdlib" "$A68_DIR/stdlib/standard.a68" -o "$A68_W/standard.pir"
    "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$A68_W/standard.pir" -o "$A68_W/standard.o"
    ar rcs "$STAGE/lib/a68-pir/liba68stdlib.a" "$A68_W/standard.o"
    ar rcs "$STAGE/lib/a68-pir/liba68rt.a" "$A68_W/a68_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o"
    cp "$A68_DIR/runtime/a68_pir_rt.c" "$STAGE/lib/a68-pir/runtime/"

    # ---- 3. Build self-hosted ($OPT) macOS ARM64 ada-pir (10 Ada/DIANA tools + runtime) ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 ada-pir + DIANA tools..."
    ADA_LIB="$STAGE/lib/ada-pir"
    ADA_RT="$ADA_LIB/rt/$SAFE_TRIPLE"
    ADA_W="$WORK/ada"
    ADA_OUT="$ADA_W/stage_arm64"
    mkdir -p "$ADA_LIB/bin" "$ADA_LIB/runtime" "$ADA_RT" "$ADA_W/rt_work"
    cp -R "$ROOT/frontends/ada-pir/build/rtl_lib" "$ADA_LIB/rtl_lib"
    cp "$ROOT"/frontends/ada-pir/runtime/* "$ADA_LIB/runtime/"

    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_sys.ads"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_core.ads"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_core.adb" -o "$ADA_RT/ada_rt_core.o"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_flt.ads"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_flt.adb" -o "$ADA_RT/ada_rt_flt.o"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_io.ads"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_io.adb" -o "$ADA_RT/ada_rt_io.o"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_task.ads"
    "$ROOT/frontends/ada-pir/ada-pir" --no-checks $OPT --pirc="$PIRC_SELF" --target="$TRIPLE" -L "$ADA_W/rt_work/lib" -c "$ROOT/frontends/ada-pir/runtime/ada_rt_task.adb" -o "$ADA_RT/ada_rt_task.o"
    "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$ROOT/frontends/ada-pir/runtime/ada_rt_pir.pir" -o "$ADA_RT/ada_rt_pir.o"
    cp "$RT_W/pir_rt.o" "$ADA_RT/pir_rt.o"
    cp "$RT_W/pir_os.o" "$ADA_RT/pir_os.o"
    touch "$ADA_RT/.ready"

    env OPT="$OPT" TARGET="$TRIPLE" ADA_RT_DIR="$ADA_RT" PIRC="$PIRC_SELF" \
        sh "$ROOT/frontends/ada-pir/build_selfhost.sh" "$ADA_OUT"
    cp "$ADA_OUT/bin/"* "$ADA_LIB/bin/"
    chmod 755 "$ADA_LIB/bin/"* "$STAGE/bin/"*

    # ---- 4. Build self-hosted ($OPT) macOS ARM64 pl1-pir + libpl1rt.a ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 pl1-pir + runtime..."
    PL1_W="$WORK/pl1"
    mkdir -p "$PL1_W/pir" "$PL1_W/obj" "$STAGE/lib/pl1-pir/runtime"
    PL1_DIR="$ROOT/frontends/pl1-pir"
    PL1_HOST="$PL1_DIR/bin/pl1-pir"
    PL1_INC="$PL1_DIR/multics/include"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT \
        -c "$PL1_DIR/runtime/pl1_pir_rt.c" -o "$PL1_W/pl1_pir_rt.o"
    ar rcs "$STAGE/lib/pl1-pir/libpl1rt.a" \
        "$PL1_W/pl1_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o"
    cp "$PL1_DIR/runtime/pl1_pir_rt.c" "$STAGE/lib/pl1-pir/runtime/"
    ( cd "$PL1_DIR" && \
      for sub in "multics/p1:p1" "multics/p2:p2" "multics/p3:p3" "src/shims:shim" "src:src"; do
          sdir="${sub%:*}"
          spfx="${sub#*:}"
          for f in "$sdir"/*.pl1; do
              [ -f "$f" ] || continue
              base="${spfx}_$(basename "$f" .pl1)"
              dflags=""
              case "$base" in
                  src_pl1_stat_|src_pl1_nodes_template_|src_pl1_data) dflags="--define-globals" ;;
              esac
              "$PL1_HOST" --target="$TRIPLE" -I "$PL1_INC" $dflags "$f" -o "$PL1_W/pir/$base.pir"
              "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$PL1_W/pir/$base.pir" -o "$PL1_W/obj/$base.o"
          done
      done )
    cc "$PL1_W"/obj/*.o "$PL1_W/pl1_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/bin/pl1-pir"

    # ---- 5. Build self-hosted ($OPT) macOS ARM64 basic-pir + libbasicrt.a ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 basic-pir + runtime..."
    BAS_W="$WORK/basic"
    mkdir -p "$BAS_W/pir" "$BAS_W/obj" "$STAGE/lib/basic-pir/runtime"
    BAS_DIR="$ROOT/frontends/basic-pir"
    COMMON_PL1="$ROOT/frontends/common/multics"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT \
        -c "$BAS_DIR/runtime/basic_pir_rt.c" -o "$BAS_W/basic_pir_rt.o"
    ar rcs "$STAGE/lib/basic-pir/libbasicrt.a" \
        "$BAS_W/basic_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o"
    cp "$BAS_DIR/runtime/basic_pir_rt.c" "$STAGE/lib/basic-pir/runtime/"
    ( cd "$BAS_DIR" && \
      "$PL1_HOST" --target="$TRIPLE" -I multics/include -I "$COMMON_PL1" "$COMMON_PL1/pir_emit_util.pl1" -o "$BAS_W/pir/c_pir_emit_util.pir" && \
      "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$BAS_W/pir/c_pir_emit_util.pir" -o "$BAS_W/obj/c_pir_emit_util.o" && \
      for f in multics/basic_data.pl1 multics/basic_next_line.pl1 multics/basic_.pl1 src/basic_pir_emit.pl1 src/basic_pir_main.pl1; do
          base="$(basename "$f" .pl1)"
          dflags=""
          if [ "$base" = "basic_data" ]; then dflags="--define-globals"; fi
          "$PL1_HOST" --target="$TRIPLE" -I multics/include -I "$COMMON_PL1" $dflags "$f" -o "$BAS_W/pir/$base.pir"
          "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$BAS_W/pir/$base.pir" -o "$BAS_W/obj/$base.o"
      done )
    cc "$BAS_W"/obj/*.o "$PL1_W/pl1_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/bin/basic-pir"

    # ---- 6. Build self-hosted ($OPT) macOS ARM64 cobol-pir + libcobolrt.a ----
    echo "[release] Building self-hosted ($OPT) macOS ARM64 cobol-pir + runtime..."
    COB_W="$WORK/cobol"
    mkdir -p "$COB_W/pir" "$COB_W/obj" "$STAGE/lib/cobol-pir/runtime"
    COB_DIR="$ROOT/frontends/cobol-pir"
    "$CC_PIR_SELF" --pirc="$PIRC_SELF" $OPT \
        -c "$COB_DIR/runtime/cobol_pir_rt.c" -o "$COB_W/cobol_pir_rt.o"
    ar rcs "$STAGE/lib/cobol-pir/libcobolrt.a" \
        "$COB_W/cobol_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o"
    cp "$COB_DIR/runtime/cobol_pir_rt.c" "$STAGE/lib/cobol-pir/runtime/"
    ( cd "$COB_DIR" && \
      "$PL1_HOST" --target="$TRIPLE" -I multics/include -I "$COMMON_PL1" "$COMMON_PL1/pir_emit_util.pl1" -o "$COB_W/pir/c_pir_emit_util.pir" && \
      "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$COB_W/pir/c_pir_emit_util.pir" -o "$COB_W/obj/c_pir_emit_util.o" && \
      for f in multics/cobol_reswd_table.pl1 multics/cobol_lex.pl1 multics/cobol_ddsyntax.pl1 multics/cobol_pdstax.pl1 src/cobol_pir_emit.pl1 src/cobol_pir_main.pl1; do
          base="$(basename "$f" .pl1)"
          dflags=""
          if [ "$base" = "cobol_reswd_table" ]; then dflags="--define-globals"; fi
          "$PL1_HOST" --target="$TRIPLE" -I multics/include -I "$COMMON_PL1" $dflags "$f" -o "$COB_W/pir/$base.pir"
          "$PIRC_SELF" --target="$TRIPLE" $OPT -c "$COB_W/pir/$base.pir" -o "$COB_W/obj/$base.o"
      done )
    cc "$COB_W"/obj/*.o "$PL1_W/pl1_pir_rt.o" "$RT_W/pir_rt.o" "$RT_W/pir_os.o" -lm -lpthread -o "$STAGE/bin/cobol-pir"
    chmod 755 "$STAGE/bin/"*

    rm -rf "$WORK"
    package_tarball_named "$PKG" "$STAGE"
    exit 0
fi

if [ "$MODE" = "linux-x64" ]; then
    PKG_TRIPLE="x86_64-unknown-linux-musl"
    PIR_TRIPLE="x86_64-unknown-linux-gnu"
    SAFE_PIR_TRIPLE="x86_64_unknown_linux_gnu"
    PKG="pirc-${VERSION}-full-${PKG_TRIPLE}"
    STAGE="$RELEASE_DIR/$PKG"
    MUSL_SYS="$RELEASE_DIR/musl-x86_64/sysroot"
    MUSL_INC="$MUSL_SYS/include"
    MUSL_LIB="$MUSL_SYS/lib"
    LX64_BIN="$RELEASE_DIR/bin-linux-x64"
    WORK="$RELEASE_DIR/work-frontends-linux-x64"

    HOST_OS="$(uname -s)"
    HOST_ARCH="$(uname -m)"
    if [ "$HOST_OS" = "Linux" ] && [ "$HOST_ARCH" = "x86_64" ]; then
        # Native Linux x86_64: run our Stage-2 self-hosted static musl (-O3) toolchain!
        PIRC_SELF="$LX64_BIN/pirc"
        PIRLD_SELF="$LX64_BIN/pirld"
        PIRBOOT_SELF="$LX64_BIN/pirboot"
        CC_PIR_SELF="$LX64_BIN/cc-pir"
    else
        # Cross-compiling from another host (e.g. macOS ARM64): use host Stage-1/Stage-2 self-hosted tools.
        PIRC_SELF="$(abs_path "${PIRC_SELFHOST:-$PIRC_HOST}")"
        CC_PIR_SELF="$(abs_path "${CC_PIR_SELFHOST:-$ROOT/frontends/cc-pir/cc-pir}")"
        PIRLD_SELF="$(abs_path "${PIRLD_SELFHOST:-$PIRLD_HOST}")"
        PIRBOOT_SELF="$PIRBOOT_HOST"
    fi

    rm -rf "$STAGE" "$WORK"
    mkdir -p "$WORK"

    # 1. Core backend-only tarball (Stage-2 self-hosted static musl at -O3)
    package_core_tarball "$PKG_TRIPLE" "$LX64_BIN/pirc" "$LX64_BIN/pirld" "$LX64_BIN/pirboot"

    stage_common_docs "$STAGE"
    mkdir -p "$STAGE/lib/cc-pir"
    cp -R "$ROOT/frontends/cc-pir/slimcc_headers" "$STAGE/lib/cc-pir/"

    # Ensure host compilers for self-hosted frontends (ada-pir, m2-pir, o7-pir, p5-pir, a68-pir, pl1-pir) exist
    echo "[release] Ensuring host ada-pir, m2-pir, o7-pir, p5-pir, a68-pir, pl1-pir are built for $OPT emission..."
    "${MAKE:-make}" -C "$ROOT" PIRC="$PIRC_SELF" PIRBOOT="$PIRBOOT_SELF" \
        build/pirc build/pirld build/pirboot ada-pir m2-pir o7-pir p5-pir a68-pir pl1-pir

    # Copy Stage-2 self-hosted static core + cc-pir + f77-pir binaries built by Makefile
    cp "$LX64_BIN/pirc" "$LX64_BIN/pirld" "$LX64_BIN/pirboot" \
       "$LX64_BIN/cc-pir" "$LX64_BIN/f77-pir" \
       "$ROOT/frontends/ada-pir/ada-pir" \
       "$STAGE/bin/"

    # Helper wrapper that links x86_64 ELF objects statically against pinned musl via self-hosted pirld
    LINK_WRAP="$WORK/link_musl_x64.sh"
    cat > "$LINK_WRAP" <<EOF
#!/bin/sh
set -eu
out=""
objs=""
while [ \$# -gt 0 ]; do
    case "\$1" in
        -o) shift; out="\$1" ;;
        -lm|-lpthread|-lc|-arch)
            if [ "\$1" = "-arch" ]; then shift; fi
            ;;
        -*) ;;
        *) objs="\$objs \$1" ;;
    esac
    shift
done
# shellcheck disable=SC2086
exec "$PIRLD_SELF" --format=elf -e _start \\
    "$MUSL_LIB/crt1.o" "$MUSL_LIB/crti.o" \\
    \$objs \\
    "$MUSL_LIB/libc.a" "$MUSL_LIB/crtn.o" \\
    -o "\$out"
EOF
    chmod 755 "$LINK_WRAP"

    # Shared Linux x86_64 PIR runtime + POSIX PAL objects
    # (pir_rt.c uses top-level __asm__ EH trampolines -> clang $OPT; static pir_os_posix.c -> self-hosted cc-pir $OPT;
    #  user-facing -fPIC .a runtime objects -> clang -fPIC $OPT for PIE Linux hosts)
    RT_W="$WORK/rt"
    mkdir -p "$RT_W"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -mno-red-zone -fno-pic -fno-pie -std=c99 -D_XOPEN_SOURCE=700 $OPT \
        -c "$ROOT/runtime/pir_rt.c" -o "$RT_W/pir_rt_static.o"
    "$CC_PIR_SELF" --target="$PIR_TRIPLE" --pirc="$PIRC_SELF" $OPT \
        -nostdinc -isystem "$SLIM_INC" -isystem "$MUSL_INC" -D_XOPEN_SOURCE=700 \
        -c "$ROOT/runtime/pir_os_posix.c" -o "$RT_W/pir_os_static.o"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 -D_XOPEN_SOURCE=700 $OPT \
        -c "$ROOT/runtime/pir_rt.c" -o "$RT_W/pir_rt_pic.o"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$ROOT/runtime/pir_os_posix.c" -o "$RT_W/pir_os_pic.o"

    # ---- 0. Cross-build Linux x86_64 f77-pir runtime (libf77rt.a) at $OPT ----
    echo "[release] Building Linux x86_64 f77-pir runtime ($OPT)..."
    F77_W="$WORK/f77"
    mkdir -p "$F77_W" "$STAGE/lib/f77-pir/runtime"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT -I"$ROOT/runtime" \
        -c "$ROOT/frontends/f77-pir/runtime/f77_pir_rt.c" -o "$F77_W/f77_pir_rt_pic.o"
    make_elf_archive "$STAGE/lib/f77-pir/libf77rt.a" \
        "$F77_W/f77_pir_rt_pic.o" "$RT_W/pir_rt_pic.o" "$RT_W/pir_os_pic.o"
    cp "$ROOT/frontends/f77-pir/runtime/f77_pir_rt.c" "$STAGE/lib/f77-pir/runtime/"

    # ---- 1. Build self-hosted static Linux x86_64 m2-pir + stdlib at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 m2-pir + stdlib..."
    M2_W="$WORK/m2"
    mkdir -p "$M2_W/sbm" "$M2_W/pir" "$M2_W/obj" "$M2_W/std_sbm" "$M2_W/std_pir" "$M2_W/std_obj"
    M2_HOST="$ROOT/frontends/m2-pir/bin/m2-pir"
    M2_DIR="$ROOT/frontends/m2-pir"
    M2_STD_DEFS="stdlib/M2RT.DEF stdlib/System.DEF stdlib/Storage.DEF stdlib/Terminal.DEF stdlib/InOut.DEF stdlib/RealInOut.DEF stdlib/FileSystem.DEF stdlib/FileUtil.DEF stdlib/Args.DEF"
    M2_STD_MODS="stdlib/System.MOD stdlib/Storage.MOD stdlib/Terminal.MOD stdlib/InOut.MOD stdlib/RealInOut.MOD stdlib/FileSystem.MOD stdlib/FileUtil.MOD stdlib/Args.MOD"
    M2_COMP_DEFS="src/M2DA.DEF src/M2SA.DEF src/M2TA.DEF src/M2LA.DEF src/M2RA.DEF src/M2HA.DEF src/M2EA.DEF src/M2CA.DEF"
    M2_COMP_MODS="src/M2DA.MOD src/M2SA.MOD src/M2TA.MOD src/M2LA.MOD src/M2RA.MOD src/M2HA.MOD src/M2EA.MOD src/M2CA.MOD src/M2Pir.MOD"

    ( cd "$M2_DIR" && \
      for f in $M2_STD_DEFS $M2_COMP_DEFS; do
          "$M2_HOST" --target="$PIR_TRIPLE" -I "$M2_W/sbm" --out-dir "$M2_W/sbm" "$f"
      done && \
      for f in $M2_STD_MODS $M2_COMP_MODS; do
          base="$(basename "$f" .MOD)"
          "$M2_HOST" --target="$PIR_TRIPLE" -I "$M2_W/sbm" -o "$M2_W/pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$M2_W/pir/$base.pir" -o "$M2_W/obj/$base.o"
      done )
    "$CC_PIR_SELF" --target="$PIR_TRIPLE" --pirc="$PIRC_SELF" $OPT \
        -nostdinc -isystem "$SLIM_INC" -isystem "$MUSL_INC" \
        -c "$M2_DIR/runtime/m2_pir_rt.c" -o "$M2_W/m2_pir_rt_static.o"
    "$LINK_WRAP" "$M2_W"/obj/*.o "$M2_W/m2_pir_rt_static.o" \
        "$RT_W/pir_os_static.o" "$RT_W/pir_rt_static.o" -o "$STAGE/bin/m2-pir"

    # PIC runtime objects for user programs linked with host cc (glibc or musl)
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$M2_DIR/runtime/m2_pir_rt.c" -o "$M2_W/m2_pir_rt_pic.o"
    ( cd "$M2_DIR" && \
      for f in $M2_STD_DEFS; do
          "$M2_HOST" --target="$PIR_TRIPLE" -I "$M2_W/std_sbm" --out-dir "$M2_W/std_sbm" "$f"
      done && \
      for f in $M2_STD_MODS; do
          base="$(basename "$f" .MOD)"
          "$M2_HOST" --target="$PIR_TRIPLE" -I "$M2_W/std_sbm" -o "$M2_W/std_pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$M2_W/std_pir/$base.pir" -o "$M2_W/std_obj/$base.o"
      done )
    mkdir -p "$STAGE/lib/m2-pir/sbm" "$STAGE/lib/m2-pir/runtime"
    cp "$M2_W/std_sbm/"*.SBM "$STAGE/lib/m2-pir/sbm/"
    make_elf_archive "$STAGE/lib/m2-pir/libm2stdlib.a" \
        "$M2_W"/std_obj/*.o "$M2_W/m2_pir_rt_pic.o" "$RT_W/pir_os_pic.o" "$RT_W/pir_rt_pic.o"
    cp "$M2_DIR/runtime/m2_pir_rt.c" "$STAGE/lib/m2-pir/runtime/"

    # ---- 2. Build self-hosted static Linux x86_64 o7-pir + stdlib at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 o7-pir + stdlib..."
    OR_W="$WORK/o7"
    mkdir -p "$OR_W/smb" "$OR_W/pir" "$OR_W/obj" "$OR_W/std_smb" "$OR_W/std_pir" "$OR_W/std_obj"
    OR_HOST="$ROOT/frontends/o7-pir/bin/o7-pir"
    OR_DIR="$ROOT/frontends/o7-pir"
    OR_STD_CODE="stdlib/Args.Mod stdlib/Files.Mod stdlib/Texts.Mod stdlib/Oberon.Mod stdlib/Out.Mod stdlib/In.Mod stdlib/Strings.Mod stdlib/Math.Mod"
    OR_COMP_LIB="src/ORS.Mod src/ORB.Mod src/ORL.Mod src/ORG.Mod src/ORP.Mod"

    ( cd "$OR_DIR" && \
      "$OR_HOST" --target="$PIR_TRIPLE" -I "$OR_W/smb" --out-dir "$OR_W/smb" --sym-only stdlib/ORRT.Mod && \
      for f in $OR_STD_CODE $OR_COMP_LIB; do
          base="$(basename "$f" .Mod)"
          "$OR_HOST" --target="$PIR_TRIPLE" -I "$OR_W/smb" --out-dir "$OR_W/smb" -o "$OR_W/pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$OR_W/pir/$base.pir" -o "$OR_W/obj/$base.o"
      done && \
      "$OR_HOST" --target="$PIR_TRIPLE" -I "$OR_W/smb" --out-dir "$OR_W/smb" --main -o "$OR_W/pir/ORPir.pir" src/ORPir.Mod && \
      "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$OR_W/pir/ORPir.pir" -o "$OR_W/obj/ORPir.o" )
    "$CC_PIR_SELF" --target="$PIR_TRIPLE" --pirc="$PIRC_SELF" $OPT \
        -nostdinc -isystem "$SLIM_INC" -isystem "$MUSL_INC" \
        -c "$OR_DIR/runtime/or_pir_rt.c" -o "$OR_W/or_pir_rt_static.o"
    "$LINK_WRAP" "$OR_W"/obj/*.o "$OR_W/or_pir_rt_static.o" \
        "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/bin/o7-pir"

    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$OR_DIR/runtime/or_pir_rt.c" -o "$OR_W/or_pir_rt_pic.o"
    ( cd "$OR_DIR" && \
      "$OR_HOST" --target="$PIR_TRIPLE" -I "$OR_W/std_smb" --out-dir "$OR_W/std_smb" --sym-only stdlib/ORRT.Mod && \
      for f in $OR_STD_CODE; do
          base="$(basename "$f" .Mod)"
          "$OR_HOST" --target="$PIR_TRIPLE" -I "$OR_W/std_smb" --out-dir "$OR_W/std_smb" -o "$OR_W/std_pir/$base.pir" "$f"
          "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$OR_W/std_pir/$base.pir" -o "$OR_W/std_obj/$base.o"
      done )
    mkdir -p "$STAGE/lib/o7-pir/smb" "$STAGE/lib/o7-pir/runtime"
    cp "$OR_W/std_smb/"*.smb "$STAGE/lib/o7-pir/smb/"
    make_elf_archive "$STAGE/lib/o7-pir/libo7stdlib.a" \
        "$OR_W"/std_obj/*.o "$OR_W/or_pir_rt_pic.o" "$RT_W/pir_rt_pic.o" "$RT_W/pir_os_pic.o"
    cp "$OR_DIR/runtime/or_pir_rt.c" "$STAGE/lib/o7-pir/runtime/"

    # ---- 2b. Build self-hosted static Linux x86_64 p5-pir + pcom + p5_to_pir + libp5rt.a at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 p5-pir + pcom + p5_to_pir + runtime..."
    P5_W="$WORK/p5"
    mkdir -p "$P5_W"
    P5_DIR="$ROOT/frontends/p5-pir"
    P5_HOST="$P5_DIR/bin/p5-pir"
    "$CC_PIR_SELF" --target="$PIR_TRIPLE" --pirc="$PIRC_SELF" $OPT \
        -nostdinc -isystem "$SLIM_INC" -isystem "$MUSL_INC" -D_POSIX_C_SOURCE=200809L \
        -c "$P5_DIR/src/p5_driver.c" -o "$P5_W/p5_driver.o"
    "$LINK_WRAP" "$P5_W/p5_driver.o" "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/bin/p5-pir"

    "$P5_HOST" --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -o "$P5_W/pcom.pir" "$P5_DIR/build/stage2/pcom_pp.pas"
    "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$P5_W/pcom.pir" -o "$P5_W/pcom.o"
    "$P5_HOST" --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -o "$P5_W/p5_to_pir.pir" "$P5_DIR/build/stage2/p5_to_pir_pp.pas"
    "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$P5_W/p5_to_pir.pir" -o "$P5_W/p5_to_pir.o"
    "$CC_PIR_SELF" --target="$PIR_TRIPLE" --pirc="$PIRC_SELF" $OPT \
        -nostdinc -isystem "$SLIM_INC" -isystem "$MUSL_INC" \
        -c "$P5_DIR/runtime/p5_pir_rt.c" -o "$P5_W/p5_pir_rt_static.o"
    mkdir -p "$STAGE/lib/p5-pir/bin" "$STAGE/lib/p5-pir/runtime"
    "$LINK_WRAP" "$P5_W/pcom.o" "$P5_W/p5_pir_rt_static.o" \
        "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/lib/p5-pir/bin/pcom"
    "$LINK_WRAP" "$P5_W/p5_to_pir.o" "$P5_W/p5_pir_rt_static.o" \
        "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/lib/p5-pir/bin/p5_to_pir"
    chmod 755 "$STAGE/lib/p5-pir/bin/pcom" "$STAGE/lib/p5-pir/bin/p5_to_pir"

    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$P5_DIR/runtime/p5_pir_rt.c" -o "$P5_W/p5_pir_rt_pic.o"
    make_elf_archive "$STAGE/lib/p5-pir/libp5rt.a" \
        "$P5_W/p5_pir_rt_pic.o" "$RT_W/pir_rt_pic.o" "$RT_W/pir_os_pic.o"
    cp "$P5_DIR/runtime/p5_pir_rt.c" "$STAGE/lib/p5-pir/runtime/"

    # ---- 2c. Build self-hosted static Linux x86_64 a68-pir + stdlib + liba68rt.a at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 a68-pir + stdlib + runtime..."
    A68_W="$WORK/a68"
    mkdir -p "$A68_W"
    A68_DIR="$ROOT/frontends/a68-pir"
    A68_HOST="$A68_DIR/bin/a68-pir"
    PIRC="$PIRC_SELF" "$A68_HOST" --target="$PIR_TRIPLE" --out-dir "$A68_W" "$A68_DIR/src/rscompiler.a68" -o "$A68_W/rscompiler.pir"
    "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$A68_W/rscompiler.pir" -o "$A68_W/rscompiler.o"
    PIRC="$PIRC_SELF" "$A68_HOST" --target="$PIR_TRIPLE" -I "$A68_W" "$A68_DIR/src/a68_pir.a68" -o "$A68_W/a68_pir.pir"
    "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$A68_W/a68_pir.pir" -o "$A68_W/a68_pir.o"
    "$CC_PIR_SELF" --target="$PIR_TRIPLE" --pirc="$PIRC_SELF" $OPT \
        -nostdinc -isystem "$SLIM_INC" -isystem "$MUSL_INC" \
        -c "$A68_DIR/runtime/a68_pir_rt.c" -o "$A68_W/a68_pir_rt_static.o"
    "$LINK_WRAP" "$A68_W/rscompiler.o" "$A68_W/a68_pir.o" "$A68_W/a68_pir_rt_static.o" \
        "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/bin/a68-pir"

    mkdir -p "$STAGE/lib/a68-pir/stdlib" "$STAGE/lib/a68-pir/runtime"
    PIRC="$PIRC_SELF" "$A68_HOST" --target="$PIR_TRIPLE" --out-dir "$STAGE/lib/a68-pir/stdlib" "$A68_DIR/stdlib/standard.a68" -o "$A68_W/standard.pir"
    "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$A68_W/standard.pir" -o "$A68_W/standard.o"
    make_elf_archive "$STAGE/lib/a68-pir/liba68stdlib.a" "$A68_W/standard.o"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$A68_DIR/runtime/a68_pir_rt.c" -o "$A68_W/a68_pir_rt_pic.o"
    make_elf_archive "$STAGE/lib/a68-pir/liba68rt.a" \
        "$A68_W/a68_pir_rt_pic.o" "$RT_W/pir_rt_pic.o" "$RT_W/pir_os_pic.o"
    cp "$A68_DIR/runtime/a68_pir_rt.c" "$STAGE/lib/a68-pir/runtime/"

    # ---- 3. Build self-hosted static Linux x86_64 ada-pir (10 Ada/DIANA tools + runtime) at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 ada-pir + DIANA tools..."
    ADA_W="$WORK/ada"
    ADA_RT_MUSL="$ADA_W/rt_musl"
    ADA_OUT="$ADA_W/stage_x64"
    mkdir -p "$ADA_RT_MUSL"
    ADA_HOST="$ROOT/frontends/ada-pir/ada-pir"
    ADA_SRC_RT="$ROOT/frontends/ada-pir/runtime"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_sys.ads"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_core.ads"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_core.adb" -o "$ADA_RT_MUSL/ada_rt_core.o"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_flt.ads"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_flt.adb" -o "$ADA_RT_MUSL/ada_rt_flt.o"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_io.ads"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_io.adb" -o "$ADA_RT_MUSL/ada_rt_io.o"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_task.ads"
    "$ADA_HOST" --no-checks $OPT --pirc="$PIRC_SELF" --target="$PIR_TRIPLE" -L "$ADA_RT_MUSL/lib" -c "$ADA_SRC_RT/ada_rt_task.adb" -o "$ADA_RT_MUSL/ada_rt_task.o"
    "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$ADA_SRC_RT/ada_rt_pir.pir" -o "$ADA_RT_MUSL/ada_rt_pir.o"
    cp "$RT_W/pir_rt_static.o" "$ADA_RT_MUSL/pir_rt.o"
    cp "$RT_W/pir_os_static.o" "$ADA_RT_MUSL/pir_os.o"
    cat > "$ADA_RT_MUSL/ti3_shim.c" <<'EOF'
#include <stdint.h>
typedef struct { uint64_t lo, hi; } U128;
void __pir_divti3(U128 *, uint64_t, uint64_t, uint64_t, uint64_t);
void __pir_udivti3(U128 *, uint64_t, uint64_t, uint64_t, uint64_t);
void __pir_modti3(U128 *, uint64_t, uint64_t, uint64_t, uint64_t);
void __pir_umodti3(U128 *, uint64_t, uint64_t, uint64_t, uint64_t);
U128 __divti3(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1)  { U128 r; __pir_divti3(&r, a0, a1, b0, b1);  return r; }
U128 __udivti3(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { U128 r; __pir_udivti3(&r, a0, a1, b0, b1); return r; }
U128 __modti3(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1)  { U128 r; __pir_modti3(&r, a0, a1, b0, b1);  return r; }
U128 __umodti3(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { U128 r; __pir_umodti3(&r, a0, a1, b0, b1); return r; }
EOF
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -mno-red-zone -fno-pic -fno-pie -std=c99 $OPT \
        -c "$ADA_RT_MUSL/ti3_shim.c" -o "$ADA_RT_MUSL/ti3_shim.o"
    ADA_LINK_WRAP="$WORK/link_ada_musl_x64.sh"
    cat > "$ADA_LINK_WRAP" <<EOF
#!/bin/sh
set -eu
exec "$LINK_WRAP" "\$@" "$ADA_RT_MUSL/ti3_shim.o"
EOF
    chmod 755 "$ADA_LINK_WRAP"

    env OPT="$OPT" TARGET="$PIR_TRIPLE" CC="$ADA_LINK_WRAP" ADA_RT_DIR="$ADA_RT_MUSL" PIRC="$PIRC_SELF" \
        sh "$ROOT/frontends/ada-pir/build_selfhost.sh" "$ADA_OUT"

    ADA_LIB="$STAGE/lib/ada-pir"
    mkdir -p "$ADA_LIB/bin" "$ADA_LIB/runtime" "$ADA_LIB/rt/$SAFE_PIR_TRIPLE"
    cp "$ADA_OUT/bin/"* "$ADA_LIB/bin/"
    chmod 755 "$ADA_LIB/bin/"* "$STAGE/bin/"*
    cp -R "$ROOT/frontends/ada-pir/build/rtl_lib" "$ADA_LIB/rtl_lib"
    cp "$ADA_SRC_RT"/* "$ADA_LIB/runtime/"
    # Ship only the 5 libc-independent Ada/PIR runtime objects; ada-pir compiles
    # pir_rt.c + pir_os_posix.c on demand with host cc to match host glibc or musl ABI.
    cp "$ADA_RT_MUSL/ada_rt_core.o" \
       "$ADA_RT_MUSL/ada_rt_pir.o" \
       "$ADA_RT_MUSL/ada_rt_flt.o" \
       "$ADA_RT_MUSL/ada_rt_io.o" \
       "$ADA_RT_MUSL/ada_rt_task.o" \
       "$ADA_LIB/rt/$SAFE_PIR_TRIPLE/"
    touch "$ADA_LIB/rt/$SAFE_PIR_TRIPLE/.ready"

    # ---- 4. Build self-hosted static Linux x86_64 pl1-pir + libpl1rt.a at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 pl1-pir + runtime..."
    PL1_W="$WORK/pl1"
    mkdir -p "$PL1_W/pir" "$PL1_W/obj" "$STAGE/lib/pl1-pir/runtime"
    PL1_DIR="$ROOT/frontends/pl1-pir"
    PL1_HOST="$PL1_DIR/bin/pl1-pir"
    PL1_INC="$PL1_DIR/multics/include"
    "$CC_PIR_SELF" --target="$PIR_TRIPLE" --pirc="$PIRC_SELF" $OPT \
        -nostdinc -isystem "$SLIM_INC" -isystem "$MUSL_INC" \
        -c "$PL1_DIR/runtime/pl1_pir_rt.c" -o "$PL1_W/pl1_pir_rt_static.o"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$PL1_DIR/runtime/pl1_pir_rt.c" -o "$PL1_W/pl1_pir_rt_pic.o"
    make_elf_archive "$STAGE/lib/pl1-pir/libpl1rt.a" \
        "$PL1_W/pl1_pir_rt_pic.o" "$RT_W/pir_rt_pic.o" "$RT_W/pir_os_pic.o"
    cp "$PL1_DIR/runtime/pl1_pir_rt.c" "$STAGE/lib/pl1-pir/runtime/"
    ( cd "$PL1_DIR" && \
      for sub in "multics/p1:p1" "multics/p2:p2" "multics/p3:p3" "src/shims:shim" "src:src"; do
          sdir="${sub%:*}"
          spfx="${sub#*:}"
          for f in "$sdir"/*.pl1; do
              [ -f "$f" ] || continue
              base="${spfx}_$(basename "$f" .pl1)"
              dflags=""
              case "$base" in
                  src_pl1_stat_|src_pl1_nodes_template_|src_pl1_data) dflags="--define-globals" ;;
              esac
              "$PL1_HOST" --target="$PIR_TRIPLE" -I "$PL1_INC" $dflags "$f" -o "$PL1_W/pir/$base.pir"
              "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$PL1_W/pir/$base.pir" -o "$PL1_W/obj/$base.o"
          done
      done )
    "$LINK_WRAP" "$PL1_W"/obj/*.o "$PL1_W/pl1_pir_rt_static.o" \
        "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/bin/pl1-pir"

    # ---- 5. Build self-hosted static Linux x86_64 basic-pir + libbasicrt.a at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 basic-pir + runtime..."
    BAS_W="$WORK/basic"
    mkdir -p "$BAS_W/pir" "$BAS_W/obj" "$STAGE/lib/basic-pir/runtime"
    BAS_DIR="$ROOT/frontends/basic-pir"
    COMMON_PL1="$ROOT/frontends/common/multics"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$BAS_DIR/runtime/basic_pir_rt.c" -o "$BAS_W/basic_pir_rt_pic.o"
    make_elf_archive "$STAGE/lib/basic-pir/libbasicrt.a" \
        "$BAS_W/basic_pir_rt_pic.o" "$RT_W/pir_rt_pic.o" "$RT_W/pir_os_pic.o"
    cp "$BAS_DIR/runtime/basic_pir_rt.c" "$STAGE/lib/basic-pir/runtime/"
    ( cd "$BAS_DIR" && \
      "$PL1_HOST" --target="$PIR_TRIPLE" -I multics/include -I "$COMMON_PL1" "$COMMON_PL1/pir_emit_util.pl1" -o "$BAS_W/pir/c_pir_emit_util.pir" && \
      "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$BAS_W/pir/c_pir_emit_util.pir" -o "$BAS_W/obj/c_pir_emit_util.o" && \
      for f in multics/basic_data.pl1 multics/basic_next_line.pl1 multics/basic_.pl1 src/basic_pir_emit.pl1 src/basic_pir_main.pl1; do
          base="$(basename "$f" .pl1)"
          dflags=""
          if [ "$base" = "basic_data" ]; then dflags="--define-globals"; fi
          "$PL1_HOST" --target="$PIR_TRIPLE" -I multics/include -I "$COMMON_PL1" $dflags "$f" -o "$BAS_W/pir/$base.pir"
          "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$BAS_W/pir/$base.pir" -o "$BAS_W/obj/$base.o"
      done )
    "$LINK_WRAP" "$BAS_W"/obj/*.o "$PL1_W/pl1_pir_rt_static.o" \
        "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/bin/basic-pir"

    # ---- 6. Build self-hosted static Linux x86_64 cobol-pir + libcobolrt.a at $OPT ----
    echo "[release] Building self-hosted ($OPT) static Linux x86_64 cobol-pir + runtime..."
    COB_W="$WORK/cobol"
    mkdir -p "$COB_W/pir" "$COB_W/obj" "$STAGE/lib/cobol-pir/runtime"
    COB_DIR="$ROOT/frontends/cobol-pir"
    "$CLANG" --target=x86_64-unknown-linux-musl -nostdinc -isystem "$MUSL_INC" \
        -fno-stack-protector -fPIC -std=c99 $OPT \
        -c "$COB_DIR/runtime/cobol_pir_rt.c" -o "$COB_W/cobol_pir_rt_pic.o"
    make_elf_archive "$STAGE/lib/cobol-pir/libcobolrt.a" \
        "$COB_W/cobol_pir_rt_pic.o" "$RT_W/pir_rt_pic.o" "$RT_W/pir_os_pic.o"
    cp "$COB_DIR/runtime/cobol_pir_rt.c" "$STAGE/lib/cobol-pir/runtime/"
    ( cd "$COB_DIR" && \
      "$PL1_HOST" --target="$PIR_TRIPLE" -I multics/include -I "$COMMON_PL1" "$COMMON_PL1/pir_emit_util.pl1" -o "$COB_W/pir/c_pir_emit_util.pir" && \
      "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$COB_W/pir/c_pir_emit_util.pir" -o "$COB_W/obj/c_pir_emit_util.o" && \
      for f in multics/cobol_reswd_table.pl1 multics/cobol_lex.pl1 multics/cobol_ddsyntax.pl1 multics/cobol_pdstax.pl1 src/cobol_pir_emit.pl1 src/cobol_pir_main.pl1; do
          base="$(basename "$f" .pl1)"
          dflags=""
          if [ "$base" = "cobol_reswd_table" ]; then dflags="--define-globals"; fi
          "$PL1_HOST" --target="$PIR_TRIPLE" -I multics/include -I "$COMMON_PL1" $dflags "$f" -o "$COB_W/pir/$base.pir"
          "$PIRC_SELF" --target="$PIR_TRIPLE" $OPT -c "$COB_W/pir/$base.pir" -o "$COB_W/obj/$base.o"
      done )
    "$LINK_WRAP" "$COB_W"/obj/*.o "$PL1_W/pl1_pir_rt_static.o" \
        "$RT_W/pir_rt_static.o" "$RT_W/pir_os_static.o" -o "$STAGE/bin/cobol-pir"
    chmod 755 "$STAGE/bin/"*

    rm -rf "$WORK"
    package_tarball_named "$PKG" "$STAGE"
    exit 0
fi

echo "ERROR: unknown release mode '$MODE' (expected macos-arm64 or linux-x64)" >&2
exit 1
