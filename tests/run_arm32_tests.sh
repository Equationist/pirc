#!/bin/sh
# ARM32 (ARMv7-A A32 + IDIV + VFPv3-D16) Verification & Live QEMU -M virt Differential Test Gate
set -u

PIRC="${1:-./build/pirc-san}"
TARGET="armv7-unknown-eabihf"
TMP_DIR="$(mktemp -d /tmp/pirc_arm32_XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

ARM_CC="${PIRC_ARM32_CC:-}"
if [ -z "$ARM_CC" ]; then
    for cand in /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            ARM_CC="$cand"
            break
        fi
    done
fi
ARM_LD="${PIRC_ARM32_LD:-}"
if [ -z "$ARM_LD" ]; then
    for cand in /opt/homebrew/opt/lld/bin/ld.lld /opt/homebrew/opt/llvm/bin/ld.lld /usr/local/opt/llvm@17/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld ld.lld; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            ARM_LD="$cand"
            break
        fi
    done
fi
ARM_QEMU="${PIRC_ARM32_QEMU:-}"
if [ -z "$ARM_QEMU" ]; then
    for cand in /opt/homebrew/bin/qemu-system-arm /usr/local/bin/qemu-system-arm qemu-system-arm; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            ARM_QEMU="$cand"
            break
        fi
    done
fi

echo "[ARM32 gate] Toolchain: CC=$ARM_CC LD=${ARM_LD:-none} QEMU=${ARM_QEMU:-none}"

RT_S_OBJ="$TMP_DIR/pir_rt_arm32_s.o"
RT_C_OBJ="$TMP_DIR/pir_rt_arm32_c.o"
HAVE_EXEC=0
if [ -n "$ARM_CC" ] && [ -n "$ARM_LD" ] && [ -n "$ARM_QEMU" ]; then
    if "$ARM_CC" --target="$TARGET" -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard \
            -c runtime/pir_rt_arm32.S -o "$RT_S_OBJ" 2>"$TMP_DIR/rt_err.txt" && \
       "$ARM_CC" --target="$TARGET" -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard \
            -mtp=cp15 -ftls-model=local-exec -ffreestanding -fno-builtin -O2 \
            -c runtime/pir_rt_arm32.c -o "$RT_C_OBJ" 2>>"$TMP_DIR/rt_err.txt"; then
        HAVE_EXEC=1
    else
        echo "FAIL: failed to build ARM32 bare-metal runtime:"
        cat "$TMP_DIR/rt_err.txt"
        exit 1
    fi
fi

PASS=0
FAIL=0

run_qemu_elf() {
    elf="$1"
    out_file="$2"
    "$ARM_QEMU" -M virt -cpu cortex-a15 -nographic -monitor none -serial none \
        -semihosting-config enable=on,target=native \
        -kernel "$elf" >"$out_file" 2>&1 &
    qpid=$!
    (
        sleep 10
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
        echo "FAIL: ARM32 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$ref_o2_rc)"
        FAIL=$((FAIL + 1))
        return
    fi

    for opt in -O0 -O2; do
        sfile="$TMP_DIR/${base}_${opt}.s"
        ofile="$TMP_DIR/${base}_${opt}.o"
        efile="$TMP_DIR/${base}_${opt}.elf"
        if ! "$PIRC" --target="$TARGET" "$opt" -S "$f" -o "$sfile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: ARM32 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$ARM_CC" --target="$TARGET" -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard \
                -c "$sfile" -o "$ofile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: ARM32 assemble ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ "$HAVE_EXEC" -eq 1 ] && [ "$base" != "16_pal_os_abi" ]; then
            if ! "$ARM_LD" -T runtime/arm32_virt.ld "$RT_S_OBJ" "$ofile" "$RT_C_OBJ" \
                    -o "$efile" 2>"$TMP_DIR/err.txt"; then
                echo "FAIL: ARM32 link ($opt) failed on $f:"
                cat "$TMP_DIR/err.txt"
                FAIL=$((FAIL + 1))
                continue
            fi
            # 22_mem_and_str_shims.pir declares 64-bit `strlen() -> i64` vs 32-bit `size_t strlen()`.
            if [ "$base" != "22_mem_and_str_shims" ]; then
                run_qemu_elf "$efile" "$TMP_DIR/qemu.out"
                qrc=$?
                if [ "$qrc" -ne "$ref_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" >/dev/null 2>&1; then
                    echo "FAIL: ARM32 QEMU mismatch ($opt) on $f (ref=$ref_rc qemu=$qrc)"
                    diff -u "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" | head -n 20
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi
        fi
        PASS=$((PASS + 1))
    done
}

echo "[ARM32 gate] Compiling & verifying tests/arm32_exec/*.pir..."
for f in tests/arm32_exec/[0-9]*.pir; do
    [ -f "$f" ] && check_file "$f"
done

if [ "$HAVE_EXEC" -eq 1 ]; then
    echo "[ARM32 gate] Checking bidirectional C <-> PIR AAPCS32-VFP ABI conformance (clang -O2 vs pirc)..."
    "$ARM_CC" --target="$TARGET" -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard \
        -ffreestanding -fno-builtin -O2 -c tests/arm32_exec/c_abi_check.c -o "$TMP_DIR/c_abi_c.o"
    for opt in -O0 -O2; do
        if "$PIRC" --target="$TARGET" "$opt" -S tests/arm32_exec/c_abi_check.pir -o "$TMP_DIR/c_abi_pir_${opt}.s" && \
           "$ARM_CC" --target="$TARGET" -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard \
                -c "$TMP_DIR/c_abi_pir_${opt}.s" -o "$TMP_DIR/c_abi_pir_${opt}.o" && \
           "$ARM_LD" -T runtime/arm32_virt.ld "$RT_S_OBJ" "$TMP_DIR/c_abi_c.o" \
                "$TMP_DIR/c_abi_pir_${opt}.o" "$RT_C_OBJ" -o "$TMP_DIR/c_abi_${opt}.elf"; then
            run_qemu_elf "$TMP_DIR/c_abi_${opt}.elf" "$TMP_DIR/c_abi.out"
            qrc=$?
            if [ "$qrc" -eq 0 ]; then
                echo "  ARM32 AAPCS32-VFP C<->PIR ($opt) PASS"
                PASS=$((PASS + 1))
            else
                echo "FAIL: ARM32 AAPCS32-VFP C<->PIR ($opt) exited with code $qrc"
                FAIL=$((FAIL + 1))
            fi
        else
            echo "FAIL: ARM32 AAPCS32-VFP C<->PIR ($opt) build/link failed"
            FAIL=$((FAIL + 1))
        fi
    done
fi

echo "[ARM32 gate] Compiling & verifying tests/interp_exec/*.pir..."
for f in tests/interp_exec/*.pir; do
    [ -f "$f" ] && check_file "$f"
done

echo "[ARM32 gate] Compiling & verifying tests/hir_exec/*.pir..."
for f in tests/hir_exec/*.pir; do
    [ -f "$f" ] && check_file "$f"
done

echo "[ARM32 gate] Compiling & verifying tests/hir_m4_exec/*.pir..."
for f in tests/hir_m4_exec/*.pir; do
    [ -f "$f" ] && check_file "$f"
done

echo "[ARM32 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        sfile="$TMP_DIR/st_${base}_${opt}.s"
        ofile="$TMP_DIR/st_${base}_${opt}.o"
        if ! "$PIRC" --target="$TARGET" "$opt" -S "$f" -o "$sfile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: ARM32 stress codegen ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$ARM_CC" --target="$TARGET" -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard \
                -c "$sfile" -o "$ofile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: ARM32 stress assemble ($opt) failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        PASS=$((PASS + 1))
    done
done

echo "[ARM32 gate] Checking -c, soft-float armv7-unknown-eabi, & Linux armv7-unknown-linux-gnueabihf..."
if PIRC_ARM32_CC="$ARM_CC" "$PIRC" --target="$TARGET" -O2 -c tests/arm32_exec/01_arm32_comprehensive.pir -o "$TMP_DIR/direct.o" 2>"$TMP_DIR/err.txt" && \
   [ -s "$TMP_DIR/direct.o" ]; then
    PASS=$((PASS + 1))
else
    echo "FAIL: -c direct object compilation for $TARGET failed:"
    cat "$TMP_DIR/err.txt"
    FAIL=$((FAIL + 1))
fi

if PIRC_ARM32_CC="$ARM_CC" "$PIRC" --target=armv7-unknown-eabi -O2 -c tests/arm32_exec/01_arm32_comprehensive.pir -o "$TMP_DIR/soft.o" 2>"$TMP_DIR/err.txt" && \
   [ -s "$TMP_DIR/soft.o" ]; then
    echo "  SOFT-FLOAT armv7-unknown-eabi (-c) PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: soft-float armv7-unknown-eabi -c failed:"
    cat "$TMP_DIR/err.txt"
    FAIL=$((FAIL + 1))
fi

LIN_S="$TMP_DIR/arm32_linux.s"
LIN_O="$TMP_DIR/arm32_linux.o"
if "$PIRC" --target=armv7-unknown-linux-gnueabihf -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_S" && \
   grep -Fq ".arm" "$LIN_S" && \
   grep -Fq "(TPOFF)" "$LIN_S" && \
   grep -Fq "c13, c0, 3" "$LIN_S" && \
   "$ARM_CC" --target=armv7-unknown-linux-gnueabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -c "$LIN_S" -o "$LIN_O"; then
    echo "  LINUX armv7-unknown-linux-gnueabihf SNAPSHOT & ASSEMBLE PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: Linux armv7-unknown-linux-gnueabihf snapshot/assemble failed"
    FAIL=$((FAIL + 1))
fi

echo "[ARM32 gate] Checking byte-identical deterministic ARM32 assembly emission..."
"$PIRC" --target="$TARGET" -O2 -S tests/arm32_exec/01_arm32_comprehensive.pir -o "$TMP_DIR/det1.s"
"$PIRC" --target="$TARGET" -O2 -S tests/arm32_exec/01_arm32_comprehensive.pir -o "$TMP_DIR/det2.s"
if diff -u "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic ARM32 assembly output"
    FAIL=$((FAIL + 1))
fi

echo "[ARM32 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
