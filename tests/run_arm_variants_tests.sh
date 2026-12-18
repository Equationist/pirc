#!/bin/sh
# ARM Variants (ARMv8-M Mainline/Baseline, ARMv6, ARMv5TE, ARMv4T)
# Verification & Live QEMU Differential Test Gate
set -u

PIRC="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_arm_variants_XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

. "$(dirname "$0")/lib/host_env.sh"

ARM_CC="${PIRC_ARM_VARIANTS_CC:-}"
if [ -z "$ARM_CC" ]; then
    for cand in /usr/local/opt/llvm/bin/clang /opt/homebrew/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            ARM_CC="$cand"
            break
        fi
    done
fi

ARM_LD="${PIRC_ARM_VARIANTS_LD:-$(pir_find_ld || true)}"
ARM_QEMU="${PIRC_ARM_VARIANTS_QEMU:-}"
if [ -z "$ARM_QEMU" ]; then
    for cand in /opt/homebrew/bin/qemu-system-arm /usr/local/bin/qemu-system-arm qemu-system-arm; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            ARM_QEMU="$cand"
            break
        fi
    done
fi

echo "[ARM-VARIANTS gate] Toolchain: CC=${ARM_CC:-none} LD=${ARM_LD:-none} QEMU=${ARM_QEMU:-none}"

if [ -z "$ARM_CC" ] || [ -z "$ARM_LD" ] || [ -z "$ARM_QEMU" ]; then
    echo "FAIL: ARM-VARIANTS gate requires clang, pirld/ld.lld, and qemu-system-arm"
    exit 1
fi

PASS=0
FAIL=0

# 1. Verify --list-targets and --print-target-info round-trip for all new ARM variants
echo "[ARM-VARIANTS gate] Checking --list-targets and triple round-trip..."
"$PIRC" --list-targets >"$TMP_DIR/targets.txt" 2>"$TMP_DIR/err.txt"
for t in \
    thumbv8m.main-none-eabi \
    thumbv8m.main-none-eabihf \
    thumbv8m.base-none-eabi \
    armv6-none-eabi \
    armv6-none-eabihf \
    armv5te-none-eabi \
    armv4t-none-eabi
do
    if ! grep -q "$t" "$TMP_DIR/targets.txt"; then
        echo "FAIL: $t missing from --list-targets"
        FAIL=$((FAIL + 1))
    elif ! "$PIRC" --target="$t" --print-target-info >"$TMP_DIR/tinfo.txt" 2>"$TMP_DIR/err.txt"; then
        echo "FAIL: --print-target-info failed for $t:"
        cat "$TMP_DIR/err.txt"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
done

run_qemu_elf() {
    qflags="$1"
    elf="$2"
    out_file="$3"
    # shellcheck disable=SC2086
    "$ARM_QEMU" $qflags -nographic -monitor none -serial none \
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

check_asm_invariants() {
    cfg_name="$1"
    all_s="$2"
    case "$cfg_name" in
        v8m_main_soft)
            grep -q '\.arch armv8-m\.main' "$all_s" || { echo "FAIL: $cfg_name missing .arch armv8-m.main"; FAIL=$((FAIL + 1)); }
            grep -qE '\b(lda|ldab|ldah)\b' "$all_s" || { echo "FAIL: $cfg_name missing lda*"; FAIL=$((FAIL + 1)); }
            grep -qE '\b(stl|stlb|stlh)\b' "$all_s" || { echo "FAIL: $cfg_name missing stl*"; FAIL=$((FAIL + 1)); }
            if grep -q '\.fpu fpv5-d16' "$all_s"; then
                echo "FAIL: $cfg_name unexpectedly emitted .fpu fpv5-d16"
                FAIL=$((FAIL + 1))
            fi
            if grep -qE 'mrc[[:space:]]+p15|\(TPOFF\)' "$all_s"; then
                echo "FAIL: $cfg_name emitted forbidden CP15/TPOFF on Cortex-M"
                FAIL=$((FAIL + 1))
            fi
            ;;
        v8m_main_hf)
            grep -q '\.arch armv8-m\.main' "$all_s" || { echo "FAIL: $cfg_name missing .arch armv8-m.main"; FAIL=$((FAIL + 1)); }
            grep -q '\.fpu fpv5-d16' "$all_s" || { echo "FAIL: $cfg_name missing .fpu fpv5-d16"; FAIL=$((FAIL + 1)); }
            grep -qE '\b(lda|ldab|ldah)\b' "$all_s" || { echo "FAIL: $cfg_name missing lda*"; FAIL=$((FAIL + 1)); }
            grep -qE '\b(stl|stlb|stlh)\b' "$all_s" || { echo "FAIL: $cfg_name missing stl*"; FAIL=$((FAIL + 1)); }
            if grep -qE 'mrc[[:space:]]+p15|\(TPOFF\)' "$all_s"; then
                echo "FAIL: $cfg_name emitted forbidden CP15/TPOFF on Cortex-M"
                FAIL=$((FAIL + 1))
            fi
            ;;
        v8m_base)
            grep -q '\.arch armv8-m\.base' "$all_s" || { echo "FAIL: $cfg_name missing .arch armv8-m.base"; FAIL=$((FAIL + 1)); }
            grep -qE '\bmovw\b' "$all_s" || { echo "FAIL: $cfg_name missing movw"; FAIL=$((FAIL + 1)); }
            grep -qE '\bsdiv\b' "$all_s" || { echo "FAIL: $cfg_name missing sdiv"; FAIL=$((FAIL + 1)); }
            grep -qE '\bb\.w\b' "$all_s" || { echo "FAIL: $cfg_name missing b.w"; FAIL=$((FAIL + 1)); }
            ;;
        armv6_soft|armv6_hf)
            grep -q '\.arch armv6' "$all_s" || { echo "FAIL: $cfg_name missing .arch armv6"; FAIL=$((FAIL + 1)); }
            if grep -qE '\b(movw|movt|rbit|mls|ubfx|ldrexb|ldrexh|clrex)\b|\.arch_extension idiv|c13, c0, 3|\(TPOFF\)' "$all_s"; then
                echo "FAIL: $cfg_name emitted forbidden ARMv7/v6K instruction"
                grep -nE '\b(movw|movt|rbit|mls|ubfx|ldrexb|ldrexh|clrex)\b|\.arch_extension idiv|c13, c0, 3|\(TPOFF\)' "$all_s" | head -n 5
                FAIL=$((FAIL + 1))
            fi
            if [ "$cfg_name" = "armv6_hf" ]; then
                grep -q '\.fpu vfp' "$all_s" || { echo "FAIL: $cfg_name missing .fpu vfp"; FAIL=$((FAIL + 1)); }
            fi
            ;;
        armv5te)
            grep -q '\.arch armv5te' "$all_s" || { echo "FAIL: $cfg_name missing .arch armv5te"; FAIL=$((FAIL + 1)); }
            if grep -qE '\b(movw|movt|sxtb|sxth|uxtb|uxth|ldrex|strex|rev|rev16|usat|rbit|mls|ubfx)\b|\.arch_extension idiv|c13, c0, 3|\(TPOFF\)' "$all_s"; then
                echo "FAIL: $cfg_name emitted forbidden ARMv6/v7 instruction"
                grep -nE '\b(movw|movt|sxtb|sxth|uxtb|uxth|ldrex|strex|rev|rev16|usat|rbit|mls|ubfx)\b|\.arch_extension idiv|c13, c0, 3|\(TPOFF\)' "$all_s" | head -n 5
                FAIL=$((FAIL + 1))
            fi
            ;;
        armv4t)
            grep -q '\.arch armv4t' "$all_s" || { echo "FAIL: $cfg_name missing .arch armv4t"; FAIL=$((FAIL + 1)); }
            if grep -qE '\b(blx|clz|movw|movt|sxtb|sxth|uxtb|uxth|ldrex|strex|rev|usat|rbit|mls|ubfx)\b|pop[[:space:]]+\{[^}]*pc\}|c13, c0, 3|\(TPOFF\)' "$all_s"; then
                echo "FAIL: $cfg_name emitted forbidden ARMv5+/v6/v7 instruction"
                grep -nE '\b(blx|clz|movw|movt|sxtb|sxth|uxtb|uxth|ldrex|strex|rev|usat|rbit|mls|ubfx)\b|pop[[:space:]]+\{[^}]*pc\}|c13, c0, 3|\(TPOFF\)' "$all_s" | head -n 5
                FAIL=$((FAIL + 1))
            fi
            ;;
    esac
    PASS=$((PASS + 1))
}

run_config() {
    cfg_name="$1"
    target="$2"
    ccflags="$3"
    rt_s="$4"
    rt_c="$5"
    ldscript="$6"
    qflags="$7"

    echo "[ARM-VARIANTS gate] === Config: $cfg_name ($target) on QEMU ($qflags) ==="

    rt_s_obj="$TMP_DIR/${cfg_name}_rt_s.o"
    rt_c_obj="$TMP_DIR/${cfg_name}_rt_c.o"
    # shellcheck disable=SC2086
    if ! "$ARM_CC" --target="$target" $ccflags -c "$rt_s" -o "$rt_s_obj" 2>"$TMP_DIR/rt_err.txt" || \
       ! "$ARM_CC" --target="$target" $ccflags -ffreestanding -fno-builtin -O2 -c "$rt_c" -o "$rt_c_obj" 2>>"$TMP_DIR/rt_err.txt"; then
        echo "FAIL: failed to build runtime for $cfg_name:"
        cat "$TMP_DIR/rt_err.txt"
        FAIL=$((FAIL + 1))
        return
    fi

    all_s="$TMP_DIR/${cfg_name}_all.s"
    : > "$all_s"

    for f in tests/arm_variants_exec/[0-9]*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        if ! "$PIRC" --target="$target" --verify-hir "$f" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: $cfg_name HIR verify failed on $f:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi

        "$PIRC" --target="$target" --interp "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        "$PIRC" --target="$target" -O2 --interp "$f" >"$TMP_DIR/ref_o2.out" 2>"$TMP_DIR/ref_o2.err"
        ref_o2_rc=$?
        if [ "$ref_rc" -ne "$ref_o2_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/ref_o2.out" >/dev/null 2>&1; then
            echo "FAIL: $cfg_name interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$ref_o2_rc)"
            FAIL=$((FAIL + 1))
            continue
        fi

        for opt in -O0 -O2; do
            # Path A: -S -> strict Clang ISA assembler -> pirld -> QEMU
            sfile="$TMP_DIR/${cfg_name}_${base}_${opt}.s"
            ofile="$TMP_DIR/${cfg_name}_${base}_${opt}_asm.o"
            efile="$TMP_DIR/${cfg_name}_${base}_${opt}_asm.elf"
            if ! "$PIRC" --target="$target" "$opt" -S "$f" -o "$sfile" 2>"$TMP_DIR/err.txt"; then
                echo "FAIL: $cfg_name codegen -S ($opt) failed on $f:"
                cat "$TMP_DIR/err.txt"
                FAIL=$((FAIL + 1))
                continue
            fi
            cat "$sfile" >> "$all_s"
            # shellcheck disable=SC2086
            if ! "$ARM_CC" --target="$target" $ccflags -c "$sfile" -o "$ofile" 2>"$TMP_DIR/err.txt"; then
                echo "FAIL: $cfg_name strict Clang assemble ($opt) failed on $f:"
                cat "$TMP_DIR/err.txt"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$ARM_LD" -T "$ldscript" "$rt_s_obj" "$ofile" "$rt_c_obj" -o "$efile" 2>"$TMP_DIR/err.txt"; then
                echo "FAIL: $cfg_name pirld link asm ($opt) failed on $f:"
                cat "$TMP_DIR/err.txt"
                FAIL=$((FAIL + 1))
                continue
            fi
            run_qemu_elf "$qflags" "$efile" "$TMP_DIR/qemu.out"
            qrc=$?
            if [ "$qrc" -ne "$ref_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" >/dev/null 2>&1; then
                echo "FAIL: $cfg_name QEMU asm mismatch ($opt) on $f (ref=$ref_rc qemu=$qrc)"
                diff -u "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" | head -n 20
                FAIL=$((FAIL + 1))
                continue
            fi
            PASS=$((PASS + 1))

            # Path B: --direct-obj -c -> pirld -> QEMU
            dofile="$TMP_DIR/${cfg_name}_${base}_${opt}_dir.o"
            defile="$TMP_DIR/${cfg_name}_${base}_${opt}_dir.elf"
            if ! "$PIRC" --target="$target" "$opt" --direct-obj -c "$f" -o "$dofile" 2>"$TMP_DIR/err.txt"; then
                echo "FAIL: $cfg_name --direct-obj ($opt) failed on $f:"
                cat "$TMP_DIR/err.txt"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$ARM_LD" -T "$ldscript" "$rt_s_obj" "$dofile" "$rt_c_obj" -o "$defile" 2>"$TMP_DIR/err.txt"; then
                echo "FAIL: $cfg_name pirld link direct-obj ($opt) failed on $f:"
                cat "$TMP_DIR/err.txt"
                FAIL=$((FAIL + 1))
                continue
            fi
            run_qemu_elf "$qflags" "$defile" "$TMP_DIR/qemu.out"
            dqrc=$?
            if [ "$dqrc" -ne "$ref_rc" ] || ! diff -q "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" >/dev/null 2>&1; then
                echo "FAIL: $cfg_name QEMU direct-obj mismatch ($opt) on $f (ref=$ref_rc qemu=$dqrc)"
                diff -u "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out" | head -n 20
                FAIL=$((FAIL + 1))
                continue
            fi
            PASS=$((PASS + 1))
        done
        echo "  $cfg_name $base (-O0/-O2 asm + direct-obj QEMU): PASS (rc=$ref_rc)"
    done

    check_asm_invariants "$cfg_name" "$all_s"
}

run_config "v8m_main_soft" "thumbv8m.main-none-eabi" "-march=armv8-m.main -mthumb -mfloat-abi=soft" \
    "runtime/pir_rt_thumb2.S" "runtime/pir_rt_thumb2.c" "runtime/thumb2_mps2_an505.ld" "-M mps2-an505 -cpu cortex-m33"

run_config "v8m_main_hf" "thumbv8m.main-none-eabihf" "-march=armv8-m.main -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard" \
    "runtime/pir_rt_thumb2.S" "runtime/pir_rt_thumb2.c" "runtime/thumb2_mps3_an547.ld" "-M mps3-an547 -cpu cortex-m55"

run_config "v8m_base" "thumbv8m.base-none-eabi" "-march=armv8-m.base -mthumb -mfloat-abi=soft" \
    "runtime/pir_rt_thumb1.S" "runtime/pir_rt_thumb1.c" "runtime/thumb2_mps2_an505.ld" "-M mps2-an505 -cpu cortex-m33"

run_config "armv6_soft" "armv6-none-eabi" "-march=armv6 -marm -mfloat-abi=soft" \
    "runtime/pir_rt_arm32.S" "runtime/pir_rt_arm32.c" "runtime/arm_versatilepb.ld" "-M versatilepb -cpu arm1176"

run_config "armv6_hf" "armv6-none-eabihf" "-march=armv6 -marm -mfpu=vfp -mfloat-abi=hard" \
    "runtime/pir_rt_arm32.S" "runtime/pir_rt_arm32.c" "runtime/arm_versatilepb.ld" "-M versatilepb -cpu arm1176"

run_config "armv5te" "armv5te-none-eabi" "-march=armv5te -marm -mfloat-abi=soft" \
    "runtime/pir_rt_arm32.S" "runtime/pir_rt_arm32.c" "runtime/arm_versatilepb.ld" "-M versatilepb -cpu arm926"

run_config "armv4t" "armv4t-none-eabi" "-march=armv4t -marm -mfloat-abi=soft" \
    "runtime/pir_rt_arm32.S" "runtime/pir_rt_arm32.c" "runtime/arm_versatilepb.ld" "-M versatilepb -cpu ti925t"

# Also verify Linux triples for pre-v7 ARM32 emit no CP15 TPIDRURO / TPOFF and execute TLS+invoke live on QEMU
run_linux_tls_check() {
    cfg_name="$1"
    lin_tgt="$2"
    cc_tgt="$3"
    ccflags="$4"
    qflags="$5"
    rt_s_obj="$TMP_DIR/${cfg_name}_rt_s.o"
    rt_c_obj="$TMP_DIR/${cfg_name}_rt_c.o"
    f="tests/arm_variants_exec/06_tls_and_exceptions.pir"

    for opt in -O0 -O2; do
        sfile="$TMP_DIR/lin_${cfg_name}_${opt}.s"
        ofile="$TMP_DIR/lin_${cfg_name}_${opt}_asm.o"
        efile="$TMP_DIR/lin_${cfg_name}_${opt}_asm.elf"
        dofile="$TMP_DIR/lin_${cfg_name}_${opt}_dir.o"
        defile="$TMP_DIR/lin_${cfg_name}_${opt}_dir.elf"
        if ! "$PIRC" --target="$lin_tgt" "$opt" -S "$f" -o "$sfile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: $lin_tgt codegen -S ($opt) failed:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        if grep -qE 'c13, c0, 3|\(TPOFF\)|\.section[[:space:]]+\.t(data|bss)' "$sfile"; then
            echo "FAIL: $lin_tgt ($opt) emitted forbidden TPIDRURO/ELF TLS:"
            grep -nE 'c13, c0, 3|\(TPOFF\)|\.section[[:space:]]+\.t(data|bss)' "$sfile" | head -n 5
            FAIL=$((FAIL + 1))
            continue
        fi
        # shellcheck disable=SC2086
        if ! "$ARM_CC" --target="$cc_tgt" $ccflags -c "$sfile" -o "$ofile" 2>"$TMP_DIR/err.txt" || \
           ! "$ARM_LD" -T runtime/arm_versatilepb.ld "$rt_s_obj" "$ofile" "$rt_c_obj" -o "$efile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: $lin_tgt asm build ($opt) failed:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        run_qemu_elf "$qflags" "$efile" "$TMP_DIR/qemu.out"
        qrc=$?
        if [ "$qrc" -ne 0 ]; then
            echo "FAIL: $lin_tgt QEMU asm ($opt) exited rc=$qrc (expected 0)"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$PIRC" --target="$lin_tgt" "$opt" --direct-obj -c "$f" -o "$dofile" 2>"$TMP_DIR/err.txt" || \
           ! "$ARM_LD" -T runtime/arm_versatilepb.ld "$rt_s_obj" "$dofile" "$rt_c_obj" -o "$defile" 2>"$TMP_DIR/err.txt"; then
            echo "FAIL: $lin_tgt direct-obj build ($opt) failed:"
            cat "$TMP_DIR/err.txt"
            FAIL=$((FAIL + 1))
            continue
        fi
        run_qemu_elf "$qflags" "$defile" "$TMP_DIR/qemu.out"
        dqrc=$?
        if [ "$dqrc" -ne 0 ]; then
            echo "FAIL: $lin_tgt QEMU direct-obj ($opt) exited rc=$dqrc (expected 0)"
            FAIL=$((FAIL + 1))
            continue
        fi
        PASS=$((PASS + 1))
    done
    echo "  $lin_tgt 06_tls_and_exceptions (-O0/-O2 asm + direct-obj QEMU): PASS"
}

echo "[ARM-VARIANTS gate] === Pre-v7 Linux TLS + invoke regression checks ==="
run_linux_tls_check "armv4t" "armv4t-unknown-linux-gnueabi" "armv4t-none-eabi" \
    "-march=armv4t -marm -mfloat-abi=soft" "-M versatilepb -cpu ti925t"
run_linux_tls_check "armv5te" "armv5te-unknown-linux-gnueabi" "armv5te-none-eabi" \
    "-march=armv5te -marm -mfloat-abi=soft" "-M versatilepb -cpu arm926"
run_linux_tls_check "armv6_soft" "armv6-unknown-linux-gnueabi" "armv6-none-eabi" \
    "-march=armv6 -marm -mfloat-abi=soft" "-M versatilepb -cpu arm1176"
run_linux_tls_check "armv6_hf" "armv6-unknown-linux-gnueabihf" "armv6-none-eabihf" \
    "-march=armv6 -marm -mfpu=vfp -mfloat-abi=hard" "-M versatilepb -cpu arm1176"

echo "[ARM-VARIANTS gate] Summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
