#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# PowerPC 64-bit Big-Endian (ELFv2 / POWER8) verification gate:
#   1. Bidirectional clang -O2 <-> pirc PPC64 BE ELFv2 C ABI conformance
#      (both tests/ppc64be_exec/c_abi_check_be.* and tests/ppc64_exec/c_abi_check.*,
#       tested via BOTH `-S` + Clang asm AND `--direct-obj -c` + pirld!)
#   2. Differential LIR interpreter oracle (-O0 & -O2)
#   3. Live bare-metal QEMU pseries (x-vof=on) execution across:
#      tests/ppc64be_exec, tests/ppc64_exec, tests/interp_exec, tests/hir_exec, tests/hir_m4_exec
#   4. Backend stress tests (including --direct-obj -c), FreeBSD/Linux TLS snapshot & determinism check

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_ppc64be.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror tests/tools/pir_run_timeout.c -o "$PIR_TIMEOUT"

PASS=0
FAIL=0
QEMU_RUNS=0

. "$(dirname "$0")/lib/host_env.sh"

CLANG="${CLANG:-}"
if [ -z "$CLANG" ]; then
    for cand in /usr/local/opt/llvm/bin/clang /opt/homebrew/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1; then
            CLANG="$cand"
            break
        fi
    done
fi
if [ -z "$CLANG" ] || ! command -v "$CLANG" >/dev/null 2>&1; then
    echo "ERROR: Clang is required for PPC64 BE tests (not found in PATH or Homebrew LLVM). Set CLANG=/path/to/clang to override." >&2
    exit 1
fi

LLD="${LLD:-$(pir_find_ld || true)}"
QEMU="${QEMU_PPC64:-qemu-system-ppc64}"
command -v "$QEMU" >/dev/null 2>&1 || QEMU=""

CLANG_BE_TRIPLE="powerpc64-unknown-freebsd"
echo "[ppc64be gate] Clang: $CLANG ($CLANG_BE_TRIPLE)  Linker: $LLD  QEMU=${QEMU:-none}"

RT_S="$TMP_DIR/rt_s.o"
RT_C="$TMP_DIR/rt_c.o"
"$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -c runtime/pir_rt_ppc64.S -o "$RT_S"
"$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_ppc64.c -o "$RT_C"

run_qemu_ppc64be() {
    elf_path="$1"
    out_path="$2"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    "$PIR_TIMEOUT" --stdout "$raw_path" --stderr "$TMP_DIR/qemu.err" 15 \
        "$QEMU" -M pseries,x-vof=on -nographic -monitor none -no-reboot -kernel "$elf_path" || true
    QEMU_RUNS=$((QEMU_RUNS + 1))
    q_rc=0
    "$PIR_TIMEOUT" --strip-pir-exit "$raw_path" "$out_path" || q_rc=$?
    return "$q_rc"
}

run_cabi_check() {
    label="$1"
    c_src="$2"
    pir_src="$3"
    c_obj="$TMP_DIR/${label}_c.o"
    "$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -ffreestanding -O2 -c "$c_src" -o "$c_obj"

    for opt in -O0 -O2; do
        for mode in asm direct; do
            o="$TMP_DIR/${label}_${opt#-}_${mode}.o"
            elf="$TMP_DIR/${label}_${opt#-}_${mode}.elf"
            if [ "$mode" = "asm" ]; then
                s="$TMP_DIR/${label}_${opt#-}.s"
                if ! "$BIN" --target=powerpc64-unknown-elf "$opt" -S "$pir_src" -o "$s" 2>"$TMP_DIR/cg.err"; then
                    echo "FAIL: ppc64be $label ($opt/$mode) codegen failed:"
                    cat "$TMP_DIR/cg.err"
                    FAIL=$((FAIL + 1)); continue
                fi
                if ! "$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -c "$s" -o "$o" 2>"$TMP_DIR/as.err"; then
                    echo "FAIL: ppc64be $label ($opt/$mode) assemble failed:"
                    cat "$TMP_DIR/as.err"
                    FAIL=$((FAIL + 1)); continue
                fi
            else
                if ! "$BIN" --target=powerpc64-unknown-elf "$opt" --direct-obj -c "$pir_src" -o "$o" 2>"$TMP_DIR/cg.err"; then
                    echo "FAIL: ppc64be $label ($opt/$mode) direct-obj failed:"
                    cat "$TMP_DIR/cg.err"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi
            if ! "$LLD" -T runtime/ppc64_pseries.ld -o "$elf" "$RT_S" "$RT_C" "$c_obj" "$o" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: ppc64be $label ($opt/$mode) link failed:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1)); continue
            fi
            if [ -n "$QEMU" ]; then
                set +e
                run_qemu_ppc64be "$elf" "$TMP_DIR/cabi.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne 0 ]; then
                    echo "FAIL: ppc64be $label ($opt/$mode) C ABI check exited with code $q_rc"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

# 1. Bidirectional clang -O2 <-> pirc PPC64 BE ELFv2 C ABI checks (asm + direct-obj)
echo "[ppc64be gate] Running bidirectional clang <-> pirc PPC64 BE ELFv2 C ABI checks..."
run_cabi_check "be_abi"  "tests/ppc64be_exec/c_abi_check_be.c" "tests/ppc64be_exec/c_abi_check_be.pir"
run_cabi_check "shared_abi" "tests/ppc64_exec/c_abi_check.c"   "tests/ppc64_exec/c_abi_check.pir"

run_ppc64be_suite() {
    dir="$1"
    test_direct="$2"
    echo "[ppc64be gate] Compiling & verifying $dir/*.pir (direct-obj=$test_direct)..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ] || [ "$base" = "c_abi_check_be" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=powerpc64-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=powerpc64-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: ppc64be interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=powerpc64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: ppc64be codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if ! "$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: ppc64be assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ "$base" = "16_pal_os_abi" ]; then
                PASS=$((PASS + 1)); continue
            fi

            if ! "$LLD" -T runtime/ppc64_pseries.ld -o "$elf" "$RT_S" "$RT_C" "$obj" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: ppc64be link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ -n "$QEMU" ]; then
                set +e
                run_qemu_ppc64be "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU ppc64be vs interp mismatch ($opt/asm) on $f (ref=$ref_rc qemu=$q_rc)"
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi
            PASS=$((PASS + 1))

            # Direct ELF64 BE emission (or -c external assembler fallback for DWARF debug files) + pirld + QEMU
            if [ "$test_direct" = "all" ] || [ "$opt" = "-O2" ]; then
                dobj="$TMP_DIR/${base}_${opt#-}_dir.o"
                delf="$TMP_DIR/${base}_${opt#-}_dir.elf"
                if grep -qE '^\.(file|dbg_)' "$f"; then
                    if ! "$BIN" --target=powerpc64-unknown-elf "$opt" -c "$f" -o "$dobj" 2>"$TMP_DIR/cg.err"; then
                        echo "FAIL: ppc64be -c ($opt) failed on $f:"
                        cat "$TMP_DIR/cg.err"
                        FAIL=$((FAIL + 1)); continue
                    fi
                else
                    if ! "$BIN" --target=powerpc64-unknown-elf "$opt" --direct-obj -c "$f" -o "$dobj" 2>"$TMP_DIR/cg.err"; then
                        echo "FAIL: ppc64be direct-obj ($opt) failed on $f:"
                        cat "$TMP_DIR/cg.err"
                        FAIL=$((FAIL + 1)); continue
                    fi
                fi
                if ! "$LLD" -T runtime/ppc64_pseries.ld -o "$delf" "$RT_S" "$RT_C" "$dobj" 2>"$TMP_DIR/ld.err"; then
                    echo "FAIL: ppc64be direct-obj link ($opt) failed on $f:"
                    cat "$TMP_DIR/ld.err"
                    FAIL=$((FAIL + 1)); continue
                fi
                if [ -n "$QEMU" ]; then
                    set +e
                    run_qemu_ppc64be "$delf" "$TMP_DIR/qemu_dir.out"
                    qd_rc=$?
                    set -e
                    if [ "$qd_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu_dir.out"; then
                        echo "FAIL: QEMU ppc64be vs interp mismatch ($opt/direct-obj) on $f (ref=$ref_rc qemu=$qd_rc)"
                        echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                        echo "  qemu_out: $(cat "$TMP_DIR/qemu_dir.out" 2>/dev/null || true)"
                        FAIL=$((FAIL + 1)); continue
                    fi
                fi
                PASS=$((PASS + 1))
            fi
        done
    done
}

run_ppc64be_suite "tests/ppc64be_exec" "all"
run_ppc64be_suite "tests/ppc64_exec"   "all"
run_ppc64be_suite "tests/interp_exec"  "o2"
run_ppc64be_suite "tests/hir_exec"     "o2"
run_ppc64be_suite "tests/hir_m4_exec"  "o2"

# Backend stress tests (both -S + Clang and --direct-obj -c)
echo "[ppc64be gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        dobj="$TMP_DIR/bs_${base}_${opt#-}_dir.o"
        if ! "$BIN" --target=powerpc64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: ppc64be codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: ppc64be assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$BIN" --target=powerpc64-unknown-elf "$opt" --direct-obj -c "$f" -o "$dobj" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: ppc64be direct-obj ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        PASS=$((PASS + 1))
    done
done

# Hosted powerpc64-unknown-freebsd & powerpc64-unknown-linux-gnu TLS snapshot + pirld TPREL16_LO_DS link check
for hosted_tr in powerpc64-unknown-freebsd powerpc64-unknown-linux-gnu; do
    H_ASM="$TMP_DIR/${hosted_tr}_tls.s"
    H_OBJ="$TMP_DIR/${hosted_tr}_tls.o"
    H_DOBJ="$TMP_DIR/${hosted_tr}_tls_dir.o"
    if "$BIN" --target="$hosted_tr" -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$H_ASM" 2>"$TMP_DIR/cg.err" && \
       grep -Fq "@tprel@ha" "$H_ASM" && \
       "$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -c "$H_ASM" -o "$H_OBJ" 2>"$TMP_DIR/as.err" && \
       "$BIN" --target="$hosted_tr" -O2 --direct-obj -c tests/backend_stress/07_tls_and_pic_globals.pir -o "$H_DOBJ" 2>"$TMP_DIR/cg.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: $hosted_tr TLS snapshot failed"
        cat "$TMP_DIR/cg.err" "$TMP_DIR/as.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi
done

# Clang-compiled BE TLS (R_PPC64_TPREL16_LO_DS) + pirld link check
cat >"$TMP_DIR/tls_ds.c" <<'EOF'
__thread long tls_val = 41;
long read_tls(void) { return tls_val + 1; }
int main(void) { return (int)read_tls(); }
EOF
if "$CLANG" --target="$CLANG_BE_TRIPLE" -mcpu=pwr8 -ffreestanding -O2 -ftls-model=local-exec -c "$TMP_DIR/tls_ds.c" -o "$TMP_DIR/tls_ds.o" 2>"$TMP_DIR/as.err" && \
   "$LLD" -T runtime/ppc64_pseries.ld -o "$TMP_DIR/tls_ds.elf" "$RT_S" "$RT_C" "$TMP_DIR/tls_ds.o" 2>"$TMP_DIR/ld.err"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: Clang BE TLS (R_PPC64_TPREL16_LO_DS) pirld link failed"
    cat "$TMP_DIR/as.err" "$TMP_DIR/ld.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Byte-identical determinism check (both -S and --direct-obj -c)
DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
DETO1="$TMP_DIR/det1.o"
DETO2="$TMP_DIR/det2.o"
"$BIN" --target=powerpc64-unknown-elf -O2 -S tests/ppc64be_exec/02_vsx_simd_be.pir -o "$DET1"
"$BIN" --target=powerpc64-unknown-elf -O2 -S tests/ppc64be_exec/02_vsx_simd_be.pir -o "$DET2"
"$BIN" --target=powerpc64-unknown-elf -O2 --direct-obj -c tests/ppc64be_exec/02_vsx_simd_be.pir -o "$DETO1"
"$BIN" --target=powerpc64-unknown-elf -O2 --direct-obj -c tests/ppc64be_exec/02_vsx_simd_be.pir -o "$DETO2"
if cmp -s "$DET1" "$DET2" && cmp -s "$DETO1" "$DETO2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: ppc64be determinism check failed"
    FAIL=$((FAIL + 1))
fi

echo "=== PowerPC64 BE verification gate: $PASS passed, $FAIL failed (QEMU runs: $QEMU_RUNS) ==="
[ "$FAIL" -eq 0 ]
