#!/bin/sh
# ARM Cortex-M0 / M0+ (ARMv6-M Thumb-1) Verification & Live QEMU micro:bit Differential Test Gate
set -u

PIRC="${1:-./build/pirc-san}"
TARGET="thumbv6m-none-eabi"
TMP_DIR="$(mktemp -d /tmp/pirc_thumb1_XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

# Locate LLVM clang + lld + qemu-system-arm
T1_CC="${PIRC_THUMB1_CC:-}"
if [ -z "$T1_CC" ]; then
    for cand in /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            T1_CC="$cand"
            break
        fi
    done
fi
T1_LD="${PIRC_THUMB1_LD:-}"
if [ -z "$T1_LD" ]; then
    for cand in /opt/homebrew/opt/lld/bin/ld.lld /opt/homebrew/opt/llvm/bin/ld.lld /usr/local/opt/llvm@17/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld ld.lld; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            T1_LD="$cand"
            break
        fi
    done
fi
T1_QEMU="${PIRC_THUMB1_QEMU:-}"
if [ -z "$T1_QEMU" ]; then
    for cand in /opt/homebrew/bin/qemu-system-arm /usr/local/bin/qemu-system-arm qemu-system-arm; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            T1_QEMU="$cand"
            break
        fi
    done
fi

echo "[THUMB1/Cortex-M0 gate] Toolchain: CC=$T1_CC LD=${T1_LD:-none} QEMU=${T1_QEMU:-none}"

# Pre-compile bare-metal Cortex-M0 runtime objects (startup + freestanding helpers)
RT_S_OBJ="$TMP_DIR/pir_rt_thumb1_s.o"
RT_C_OBJ="$TMP_DIR/pir_rt_thumb1_c.o"
HAVE_EXEC=0
if [ -n "$T1_CC" ] && [ -n "$T1_LD" ] && [ -n "$T1_QEMU" ]; then
    if "$T1_CC" --target="$TARGET" -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
            -c runtime/pir_rt_thumb1.S -o "$RT_S_OBJ" 2>"$TMP_DIR/rt_err.txt" && \
       "$T1_CC" --target="$TARGET" -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
            -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_thumb1.c -o "$RT_C_OBJ" 2>>"$TMP_DIR/rt_err.txt"; then
        HAVE_EXEC=1
    else
        echo "FAIL: failed to build Cortex-M0 bare-metal runtime:"
        cat "$TMP_DIR/rt_err.txt"
        exit 1
    fi
fi

PASS=0
FAIL=0

run_qemu_elf() {
    elf="$1"
    out_file="$2"
    "$T1_QEMU" -M microbit -nographic -monitor none -serial none \
        -semihosting-config enable=on,target=native \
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
    exec_ok="${2:-1}"
    base="$(basename "$f" .pir)"

    "$PIRC" --target="$TARGET" --interp "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
    ref_rc=$?
    "$PIRC" --target="$TARGET" -O2 --interp "$f" >"$TMP_DIR/ref_o2.out" 2>"$TMP_DIR/ref_o2.err"
    ref_o2_rc=$?
    if [ "$ref_rc" -ne "$ref_o2_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/ref_o2.out" >/dev/null 2>&1; then
        echo "FAIL: Cortex-M0 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$ref_o2_rc)"
        FAIL=$((FAIL + 1))
        return
    fi

    for opt in -O0 -O2; do
        sfile="$TMP_DIR/${base}_${opt}.s"
        ofile="$TMP_DIR/${base}_${opt}.o"
        efile="$TMP_DIR/${base}_${opt}.elf"
        if ! "$PIRC" --target="$TARGET" "$opt" -S "$f" -o "$sfile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: Cortex-M0 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$T1_CC" --target="$TARGET" -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
                -c "$sfile" -o "$ofile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: Cortex-M0 assemble ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ "$HAVE_EXEC" -eq 1 ] && [ "$exec_ok" -eq 1 ]; then
            if ! "$T1_LD" -T runtime/cortex_m0.ld "$RT_S_OBJ" "$ofile" "$RT_C_OBJ" \
                    -o "$efile" 2>"$TMP_DIR/err.txt"; then
                echo "FAIL: Cortex-M0 link ($opt) failed on $f:"
                cat "$TMP_DIR/err.txt"
                FAIL=$((FAIL + 1))
                continue
            fi
            # 22_mem_and_str_shims.pir declares 64-bit `strlen() -> i64` vs 32-bit `size_t strlen()`.
            if [ "$base" != "22_mem_and_str_shims" ]; then
                run_qemu_elf "$efile" "$TMP_DIR/qemu.out"
                qrc=$?
                if [ "$qrc" -ne "$ref_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" >/dev/null 2>&1; then
                    echo "FAIL: Cortex-M0 QEMU mismatch ($opt) on $f (ref=$ref_rc qemu=$qrc)"
                    diff -u "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" | head -n 20
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi
        fi
        PASS=$((PASS + 1))
    done
}

echo "[THUMB1/Cortex-M0 gate] Compiling & verifying tests/thumb1_exec/*.pir..."
for f in tests/thumb1_exec/[0-9]*.pir; do
    [ -f "$f" ] && check_file "$f" 1
done

if [ "$HAVE_EXEC" -eq 1 ]; then
    echo "[THUMB1/Cortex-M0 gate] Checking bidirectional C <-> PIR AAPCS32 soft-float ABI (clang -O2 vs pirc)..."
    "$T1_CC" --target="$TARGET" -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -ffreestanding -fno-builtin -O2 -c tests/thumb1_exec/c_abi_check.c -o "$TMP_DIR/c_abi_c.o"
    for opt in -O0 -O2; do
        if "$PIRC" --target="$TARGET" "$opt" -S tests/thumb1_exec/c_abi_check.pir -o "$TMP_DIR/c_abi_pir_${opt}.s" && \
           "$T1_CC" --target="$TARGET" -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
                -c "$TMP_DIR/c_abi_pir_${opt}.s" -o "$TMP_DIR/c_abi_pir_${opt}.o" && \
           "$T1_LD" -T runtime/cortex_m0.ld "$RT_S_OBJ" "$TMP_DIR/c_abi_c.o" \
                "$TMP_DIR/c_abi_pir_${opt}.o" "$RT_C_OBJ" -o "$TMP_DIR/c_abi_${opt}.elf"; then
            run_qemu_elf "$TMP_DIR/c_abi_${opt}.elf" "$TMP_DIR/c_abi.out"
            qrc=$?
            if [ "$qrc" -eq 0 ]; then
                echo "  AAPCS32 soft-float C<->PIR ($opt) PASS"
                PASS=$((PASS + 1))
            else
                echo "FAIL: AAPCS32 soft-float C<->PIR ($opt) exited with code $qrc"
                FAIL=$((FAIL + 1))
            fi
        else
            echo "FAIL: AAPCS32 soft-float C<->PIR ($opt) build/link failed"
            FAIL=$((FAIL + 1))
        fi
    done
fi

echo "[THUMB1/Cortex-M0 gate] Running differential execution across interp_exec, hir_exec & hir_m4_exec..."
for dir in tests/interp_exec tests/hir_exec tests/hir_m4_exec; do
    for f in "$dir"/[0-9]*.pir; do
        [ -f "$f" ] || continue
        case "$(basename "$f")" in
            *pal_os_abi*) continue ;;
            # 16 KiB micro:bit SRAM cannot fit tests that allocate >16 KiB stack/globals:
            # still verify full Cortex-M0 codegen & ARMv6-M assembly for them!
            05_mem_and_globals.pir|11_r5_soundness_fixes.pir|12_r10_varargs_and_overalign.pir|15_r15_comprehensive_fixes.pir)
                check_file "$f" 0 ;;
            *)
                check_file "$f" 1 ;;
        esac
    done
done

echo "[THUMB1/Cortex-M0 gate] Checking -c cross-assembly and triple aliases..."
for tr in thumbv6m-none-eabi thumbv6m-unknown-eabi armv6m-none-eabi cortex-m0; do
    if "$PIRC" --target="$tr" -O2 -c tests/thumb1_exec/01_thumb1_comprehensive.pir -o "$TMP_DIR/alias_${tr}.o" 2>"$TMP_DIR/err.txt"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: -c cross-assembly failed for $tr:"
        cat "$TMP_DIR/err.txt"
        FAIL=$((FAIL + 1))
    fi
done

echo "[THUMB1/Cortex-M0 gate] Checking deterministic output..."
"$PIRC" --target="$TARGET" -O2 -S tests/thumb1_exec/01_thumb1_comprehensive.pir -o "$TMP_DIR/det1.s"
"$PIRC" --target="$TARGET" -O2 -S tests/thumb1_exec/01_thumb1_comprehensive.pir -o "$TMP_DIR/det2.s"
if diff -q "$TMP_DIR/det1.s" "$TMP_DIR/det2.s" >/dev/null 2>&1; then
    PASS=$((PASS + 1))
else
    echo "FAIL: Cortex-M0 output is non-deterministic"
    FAIL=$((FAIL + 1))
fi

echo "[THUMB1/Cortex-M0 gate] $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
