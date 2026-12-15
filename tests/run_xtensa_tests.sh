#!/bin/sh
# Xtensa Call0 (dc232b / ESP32) Verification & Live QEMU dc232b Differential Test Gate
set -u

PIRC="${1:-./build/pirc-san}"
TARGET="xtensa-unknown-elf"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_xtensa_XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

XT_QEMU="${PIRC_XTENSA_QEMU:-}"
if [ -z "$XT_QEMU" ]; then
    for cand in /opt/homebrew/bin/qemu-system-xtensa /usr/local/bin/qemu-system-xtensa qemu-system-xtensa; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            XT_QEMU="$cand"
            break
        fi
    done
fi

echo "[XTENSA gate] Toolchain: PIRC=$PIRC QEMU=${XT_QEMU:-none}"

# Build our strict-C99 Xtensa Call0 assembler + ELF32 static linker
XT_ASLD="$TMP_DIR/xtensa_as_ld"
if ! cc -std=c99 -O2 -Wall -Wextra -Werror tests/xtensa_exec/xtensa_as_ld.c -o "$XT_ASLD" 2>"$TMP_DIR/asld_err.txt"; then
    echo "FAIL: failed to build xtensa_as_ld:"
    cat "$TMP_DIR/asld_err.txt"
    exit 1
fi

# Compile our self-hosted PIR Xtensa runtimes (core + IEEE-754 soft-float) with pirc itself!
RT_PIR_S="$TMP_DIR/pir_rt_xtensa.s"
RT_SF_S="$TMP_DIR/pir_rt_xtensa_sf.s"
if ! "$PIRC" --target="$TARGET" -O2 -S runtime/pir_rt_xtensa.pir -o "$RT_PIR_S" 2>"$TMP_DIR/rt_err.txt"; then
    echo "FAIL: failed to compile runtime/pir_rt_xtensa.pir:"
    cat "$TMP_DIR/rt_err.txt"
    exit 1
fi
if ! "$PIRC" --target="$TARGET" -O2 -S runtime/pir_rt_xtensa_sf.pir -o "$RT_SF_S" 2>>"$TMP_DIR/rt_err.txt"; then
    echo "FAIL: failed to compile runtime/pir_rt_xtensa_sf.pir:"
    cat "$TMP_DIR/rt_err.txt"
    exit 1
fi

HAVE_EXEC=0
if [ -n "$XT_QEMU" ]; then
    HAVE_EXEC=1
fi

PASS=0
FAIL=0

run_qemu_elf() {
    elf="$1"
    out_file="$2"
    "$XT_QEMU" -M sim -cpu dc232b -nographic -monitor none -semihosting \
        -kernel "$elf" >"$out_file" 2>&1 &
    qpid=$!
    (
        sleep 15
        kill -9 "$qpid" 2>/dev/null
    ) >/dev/null 2>&1 &
    wpid=$!
    wait "$qpid" 2>/dev/null
    qrc=$?
    kill "$wpid" 2>/dev/null
    wait "$wpid" 2>/dev/null
    return $qrc
}

check_file() {
    f="$1"
    base="$(basename "$f" .pir)"

    "$PIRC" --target="$TARGET" --interp "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
    ref_rc=$?
    "$PIRC" --target="$TARGET" -O2 --interp "$f" >"$TMP_DIR/ref_o2.out" 2>"$TMP_DIR/ref_o2.err"
    ref_o2_rc=$?
    if [ "$ref_rc" -ne "$ref_o2_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/ref_o2.out" >/dev/null 2>&1; then
        echo "FAIL: Xtensa interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$ref_o2_rc)"
        FAIL=$((FAIL + 1))
        return
    fi

    for opt in -O0 -O2; do
        sfile="$TMP_DIR/${base}_${opt}.s"
        efile="$TMP_DIR/${base}_${opt}.elf"
        if ! "$PIRC" --target="$TARGET" "$opt" -S "$f" -o "$sfile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: Xtensa codegen ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$XT_ASLD" -o "$efile" runtime/pir_rt_xtensa.S "$RT_PIR_S" "$RT_SF_S" "$sfile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: Xtensa assemble/link ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ "$HAVE_EXEC" -eq 1 ]; then
            run_qemu_elf "$efile" "$TMP_DIR/qemu.out"
            qrc=$?
            if [ "$qrc" -ne "$ref_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" >/dev/null 2>&1; then
                echo "FAIL: Xtensa QEMU mismatch ($opt) on $f (ref=$ref_rc qemu=$qrc)"
                diff -u "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" | head -n 20
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
}

echo "[XTENSA gate] Compiling & verifying tests/xtensa_exec/*.pir..."
for f in tests/xtensa_exec/[0-9]*.pir; do
    [ -f "$f" ] && check_file "$f"
done

echo "[XTENSA gate] Running differential execution across interp_exec, hir_exec & hir_m4_exec..."
for dir in tests/interp_exec tests/hir_exec tests/hir_m4_exec; do
    for f in "$dir"/[0-9]*.pir; do
        [ -f "$f" ] || continue
        case "$(basename "$f")" in
            *pal_os_abi*) continue ;;
            *) check_file "$f" ;;
        esac
    done
done

echo "[XTENSA gate] Checking triple aliases (esp32, bare-metal, linux)..."
for tr in xtensa-esp32-elf xtensa-unknown-elf xtensa-none-elf xtensa-unknown-linux-gnu xtensa; do
    if "$PIRC" --target="$tr" -O2 -S tests/xtensa_exec/01_xtensa_comprehensive.pir -o "$TMP_DIR/alias_${tr}.s" 2>"$TMP_DIR/err.txt"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: codegen failed for $tr:"
        cat "$TMP_DIR/err.txt"
        FAIL=$((FAIL + 1))
    fi
done

echo "[XTENSA gate] Checking deterministic output..."
"$PIRC" --target="$TARGET" -O2 -S tests/xtensa_exec/01_xtensa_comprehensive.pir -o "$TMP_DIR/det1.s"
"$PIRC" --target="$TARGET" -O2 -S tests/xtensa_exec/01_xtensa_comprehensive.pir -o "$TMP_DIR/det2.s"
if diff -q "$TMP_DIR/det1.s" "$TMP_DIR/det2.s" >/dev/null 2>&1; then
    PASS=$((PASS + 1))
else
    echo "FAIL: Xtensa output is non-deterministic"
    FAIL=$((FAIL + 1))
fi

echo "[XTENSA gate] $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
