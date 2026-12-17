#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# RISC-V RV32EC (ILP32E, x0..x15 only, 16-bit RVC, no M/A/F/D) backend gate:
#   1. Differential LIR interpreter oracle (riscv32ec-unknown-elf -O0 & -O2)
#   2. Direct ELF32 object emission (--direct-obj -c) + pirld linking
#   3. Assembly emission (-S) verified with clang --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e
#   4. llvm-readelf / llvm-objdump audit: e_flags=0x9 (RVC, RVE), genuine 16-bit RVC encodings,
#      zero x16..x31 registers, zero M/A/F/D instructions
#   5. Live QEMU bare-metal execution on qemu-system-riscv32 -M virt -cpu rv32e,c=true,zicsr=true

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_rv32ec.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0
QEMU_RUNS=0
RVC_INSN_TOTAL=0

. "$(dirname "$0")/lib/host_env.sh"

# Locate RV32EC-capable clang + llvm-objdump + llvm-readelf
RVCC="${PIRC_RV32EC_CC:-}"
LLVM_BIN=""
if [ -z "$RVCC" ]; then
    for cand in /usr/local/opt/llvm/bin/clang /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm@17/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1 && \
           printf '.attribute arch, "rv32ec"\n.option rvc\n.text\nret\n' | \
           "$cand" --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e -x assembler -c - -o "$TMP_DIR/probe.o" 2>/dev/null; then
            RVCC="$cand"
            LLVM_BIN="$(dirname "$cand")"
            break
        fi
    done
else
    LLVM_BIN="$(dirname "$RVCC")"
fi

OBJDUMP=""
READELF=""
for cand in "${LLVM_BIN:+$LLVM_BIN/llvm-objdump}" /usr/local/opt/llvm/bin/llvm-objdump /opt/homebrew/opt/llvm/bin/llvm-objdump llvm-objdump; do
    if [ -n "$cand" ] && command -v "$cand" >/dev/null 2>&1; then
        OBJDUMP="$cand"
        break
    fi
done
for cand in "${LLVM_BIN:+$LLVM_BIN/llvm-readelf}" /usr/local/opt/llvm/bin/llvm-readelf /opt/homebrew/opt/llvm/bin/llvm-readelf llvm-readelf; do
    if [ -n "$cand" ] && command -v "$cand" >/dev/null 2>&1; then
        READELF="$cand"
        break
    fi
done

# Locate pirld (preferred) or ld.lld
RVLD="${PIRC_RV32EC_LD:-$(pir_find_ld || true)}"

# Locate qemu-system-riscv32
QEMU_RV32="${QEMU_RV32:-}"
if [ -z "$QEMU_RV32" ]; then
    for cand in qemu-system-riscv32 /opt/homebrew/bin/qemu-system-riscv32 /usr/local/bin/qemu-system-riscv32; do
        if command -v "$cand" >/dev/null 2>&1; then
            QEMU_RV32="$cand"
            break
        fi
    done
fi

# Build SIGKILL timeout wrapper for QEMU invocations
TIMEOUT_BIN="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 tests/tools/pir_run_timeout.c -o "$TIMEOUT_BIN"

echo "[RV32EC gate] Toolchain: CC=${RVCC:-none} LD=${RVLD:-none} QEMU=${QEMU_RV32:-none} OBJDUMP=${OBJDUMP:-none}"

# Verify --print-target-info & canonical triple aliases
for alias in riscv32ec-unknown-elf riscv32ec rv32ec riscv32e rv32e; do
    if ! "$BIN" --target="$alias" --print-target-info 2>/dev/null | grep -Fq "triple=riscv32ec-unknown-elf"; then
        echo "FAIL: target alias '$alias' did not resolve to riscv32ec-unknown-elf"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
done

# Build bare-metal RV32EC runtime objects with clang -march=rv32ec -mabi=ilp32e -mno-relax
RT_OBJS=""
if [ -n "$RVCC" ] && [ -n "$RVLD" ]; then
    if "$RVCC" --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e -mno-relax -c runtime/pir_rt_rv32ec.S -o "$TMP_DIR/pir_rt_rv32ec_s.o" && \
       "$RVCC" --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e -mno-relax -ffreestanding -O2 -c runtime/pir_rt_rv32ec.c -o "$TMP_DIR/pir_rt_rv32ec_c.o"; then
        RT_OBJS="$TMP_DIR/pir_rt_rv32ec_s.o $TMP_DIR/pir_rt_rv32ec_c.o"
    else
        echo "FAIL: failed to compile RV32EC bare-metal runtime"
        FAIL=$((FAIL + 1))
    fi
fi

audit_rv32ec_obj() {
    obj="$1"
    label="$2"
    if [ -n "$READELF" ]; then
        flags="$("$READELF" -h "$obj" 2>/dev/null | grep -E "Flags:" || true)"
        if ! printf '%s\n' "$flags" | grep -Fq "0x9" || \
           ! printf '%s\n' "$flags" | grep -Fq "RVC" || \
           ! printf '%s\n' "$flags" | grep -Fq "RVE"; then
            echo "FAIL: bad ELF e_flags on $label: $flags"
            FAIL=$((FAIL + 1))
            return 1
        fi
    fi
    if [ -n "$OBJDUMP" ]; then
        dis="$TMP_DIR/audit.dis"
        "$OBJDUMP" -d --mattr=+e,+c,+zicsr --no-show-raw-insn=false "$obj" >"$dis" 2>&1 || \
        "$OBJDUMP" -d "$obj" >"$dis" 2>&1

        # Count genuine 16-bit RVC instructions (4 hex digits in encoding column)
        rvc_cnt="$(awk '/^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]{4}[[:space:]]/ { c++ } END { print c+0 }' "$dis")"
        RVC_INSN_TOTAL=$((RVC_INSN_TOTAL + rvc_cnt))
        if [ "$rvc_cnt" -eq 0 ]; then
            echo "FAIL: zero 16-bit RVC instructions emitted in $label"
            FAIL=$((FAIL + 1))
            return 1
        fi

        # Extract instruction lines only (skip labels and .LJT data if any)
        # Check for forbidden x16..x31 registers (a6, a7, s2..s11, t3..t6, x16..x31)
        bad_reg="$(awk '/^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]{4,8}[[:space:]]/ {
            sub(/^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]+[[:space:]]+/, "");
            sub(/#.*/, "");
            print
        }' "$dis" | grep -E '(^|[^[:alnum:]_.])(a6|a7|s2|s3|s4|s5|s6|s7|s8|s9|s10|s11|t3|t4|t5|t6|x1[6-9]|x2[0-9]|x3[01]|f[ats][0-9]+)([^[:alnum:]_.]|$)' || true)"
        if [ -n "$bad_reg" ]; then
            echo "FAIL: forbidden x16..x31 or FP register in $label:"
            printf '%s\n' "$bad_reg" | head -n 10
            FAIL=$((FAIL + 1))
            return 1
        fi

        # Check for forbidden M/A/F/D instructions or <unknown>
        bad_op="$(awk '/^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]{4,8}[[:space:]]/ {
            sub(/^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]+[[:space:]]+/, "");
            print $1
        }' "$dis" | grep -E '^(mul|mulh|mulhu|mulhsu|div|divu|rem|remu|lr\.w|sc\.w|amo|flw|fld|fsw|fsd|fadd|fsub|fmul|fdiv|fsqrt|fmv|fcvt|feq|flt|fle|<unknown>)' || true)"
        if [ -n "$bad_op" ]; then
            echo "FAIL: forbidden M/A/F/D or unknown instruction in $label:"
            printf '%s\n' "$bad_op" | head -n 10
            FAIL=$((FAIL + 1))
            return 1
        fi
    fi
    return 0
}

run_rv32ec_suite() {
    dir="$1"
    echo "[RV32EC gate] Compiling, auditing & executing $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"

        # Reference interpreter run on riscv32ec-unknown-elf (-O0)
        set +e
        "$BIN" --interp --target=riscv32ec-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=riscv32ec-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: RV32EC interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            as_obj="$TMP_DIR/${base}_${opt#-}_as.o"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            # 1. Verify -S assembly emission and assemble with clang -march=rv32ec -mabi=ilp32e
            if ! "$BIN" --target=riscv32ec-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: RV32EC -S codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if [ -n "$RVCC" ]; then
                if ! "$RVCC" --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e -mno-relax -c "$asm" -o "$as_obj" 2>"$TMP_DIR/as.err"; then
                    echo "FAIL: RV32EC assemble ($opt) failed on $f:"
                    cat "$TMP_DIR/as.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            # 2. Verify direct ELF32 object emission (--direct-obj -c) for non-debug modules
            link_obj="$obj"
            if grep -qE '^[[:space:]]*\.(file|dbg_)' "$f"; then
                link_obj="$as_obj"
            else
                if ! "$BIN" --target=riscv32ec-unknown-elf "$opt" --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/obj.err"; then
                    echo "FAIL: RV32EC --direct-obj ($opt) failed on $f:"
                    cat "$TMP_DIR/obj.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                # 3. Audit direct .o ELF flags, 16-bit RVC density, zero x16..x31, zero M/A/F/D
                if ! audit_rv32ec_obj "$obj" "$f ($opt)"; then
                    continue
                fi
            fi

            # 4. Link .o + runtime with pirld & execute LIVE on QEMU rv32e
            if [ -n "$RT_OBJS" ] && [ -f "$link_obj" ] && [ "$base" != "16_pal_os_abi" ]; then
                if ! "$RVLD" -m elf32lriscv -T runtime/rv32_virt.ld $RT_OBJS "$link_obj" -o "$elf" 2>"$TMP_DIR/ld.err"; then
                    echo "FAIL: RV32EC pirld link ($opt) failed on $f:"
                    cat "$TMP_DIR/ld.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                if [ -n "$QEMU_RV32" ] && [ "$base" != "22_mem_and_str_shims" ]; then
                    set +e
                    "$TIMEOUT_BIN" 10 "$QEMU_RV32" -M virt -cpu rv32e,c=true,zicsr=true \
                        -nographic -monitor none -bios none \
                        -kernel "$elf" >"$TMP_DIR/qemu.out" 2>"$TMP_DIR/qemu.err"
                    q_rc=$?
                    set -e
                    QEMU_RUNS=$((QEMU_RUNS + 1))
                    if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                        echo "FAIL: QEMU RV32EC vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                        echo "  ref_out:  $(cat "$TMP_DIR/ref.out")"
                        echo "  qemu_out: $(cat "$TMP_DIR/qemu.out")"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_rv32ec_suite "tests/rv32ec_exec"
run_rv32ec_suite "tests/interp_exec"
run_rv32ec_suite "tests/hir_exec"

# Also verify -S + clang -c object path executes identically on QEMU for rv32ec_exec
if [ -n "$RVCC" ] && [ -n "$RT_OBJS" ] && [ -n "$QEMU_RV32" ]; then
    echo "[RV32EC gate] Verifying -S + clang -> pirld -> QEMU parity on tests/rv32ec_exec/*.pir..."
    for f in tests/rv32ec_exec/*.pir; do
        base="$(basename "$f" .pir)"
        asm="$TMP_DIR/asmchk_${base}.s"
        obj="$TMP_DIR/asmchk_${base}.o"
        elf="$TMP_DIR/asmchk_${base}.elf"
        "$BIN" --target=riscv32ec-unknown-elf -O2 -S "$f" -o "$asm"
        "$RVCC" --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e -mno-relax -c "$asm" -o "$obj"
        "$RVLD" -m elf32lriscv -T runtime/rv32_virt.ld $RT_OBJS "$obj" -o "$elf"
        set +e
        "$TIMEOUT_BIN" 10 "$QEMU_RV32" -M virt -cpu rv32e,c=true,zicsr=true \
            -nographic -monitor none -bios none -kernel "$elf" >"$TMP_DIR/aq.out" 2>"$TMP_DIR/aq.err"
        q_rc=$?
        set -e
        QEMU_RUNS=$((QEMU_RUNS + 1))
        if [ "$q_rc" -ne 0 ]; then
            echo "FAIL: -S + clang QEMU run failed on $f (rc=$q_rc)"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
fi

# Byte-identical determinism check (both -S and --direct-obj -c)
echo "[RV32EC gate] Checking byte-identical deterministic RV32EC emission (-S and --direct-obj)..."
"$BIN" --target=riscv32ec-unknown-elf -O2 -S tests/rv32ec_exec/01_rv32ec_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target=riscv32ec-unknown-elf -O2 -S tests/rv32ec_exec/01_rv32ec_comprehensive.pir -o "$TMP_DIR/det2.s"
"$BIN" --target=riscv32ec-unknown-elf -O2 --direct-obj -c tests/rv32ec_exec/01_rv32ec_comprehensive.pir -o "$TMP_DIR/det1.o"
"$BIN" --target=riscv32ec-unknown-elf -O2 --direct-obj -c tests/rv32ec_exec/01_rv32ec_comprehensive.pir -o "$TMP_DIR/det2.o"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s" && cmp -s "$TMP_DIR/det1.o" "$TMP_DIR/det2.o"; then
    echo "  DETERMINISM PASS (-S and --direct-obj)"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic RV32EC output"
    FAIL=$((FAIL + 1))
fi

echo "[RV32EC gate] Summary: $PASS passed, $FAIL failed (QEMU live runs: $QEMU_RUNS, 16-bit RVC insns audited: $RVC_INSN_TOTAL)"
[ "$FAIL" -eq 0 ]
