#!/usr/bin/env bash
set -euo pipefail

PIRC="${1:-./build/pirc}"
CLANG="${CLANG:-}"
if [ -z "$CLANG" ]; then
    for cand in /usr/local/opt/llvm/bin/clang /opt/homebrew/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1; then CLANG="$cand"; break; fi
    done
fi
if [ -z "$CLANG" ] || ! command -v "$CLANG" >/dev/null 2>&1; then
    echo "ERROR: Clang is required for OpenBSD tests (not found in PATH or Homebrew LLVM). Set CLANG=/path/to/clang to override." >&2
    exit 1
fi
READELF="$(dirname "$CLANG")/llvm-readelf"
[ -x "$READELF" ] || READELF=llvm-readelf
is_llvm_objdump() {
    [ -n "${1:-}" ] && "$1" --version 2>&1 | grep -qi llvm
}
if [ -z "${OBJDUMP+x}" ]; then
    OBJDUMP=""
    for _od_cand in "$(dirname "$CLANG")/llvm-objdump" /opt/homebrew/opt/llvm/bin/llvm-objdump /usr/local/opt/llvm/bin/llvm-objdump llvm-objdump "$(xcrun -f objdump 2>/dev/null || true)"; do
        [ -n "$_od_cand" ] || continue
        _od_bin=""
        case "$_od_cand" in
            /*) [ -x "$_od_cand" ] && _od_bin="$_od_cand" ;;
            *)  _od_bin="$(command -v "$_od_cand" 2>/dev/null || true)" ;;
        esac
        if is_llvm_objdump "$_od_bin"; then
            OBJDUMP="$_od_bin"
            break
        fi
    done
elif ! is_llvm_objdump "$OBJDUMP"; then
    OBJDUMP=""
fi

. "$(dirname "$0")/lib/host_env.sh"
LLD="${LLD:-$(pir_find_ld || true)}"

QEMU_RV64="$(command -v qemu-system-riscv64 || true)"
QEMU_PPC64="$(command -v qemu-system-ppc64 || true)"

TMPDIR_B="$(mktemp -d "${TMPDIR:-/tmp}/pirc_openbsd_XXXXXX")"
trap 'rm -rf "$TMPDIR_B"' EXIT

PIR_TIMEOUT="$TMPDIR_B/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror tests/tools/pir_run_timeout.c -o "$PIR_TIMEOUT"

PASS=0
FAIL=0

echo "=== OpenBSD Multi-Arch ELF Test Suite (compiler: $PIRC) ==="

# 1. Verify ELF object emission & UNIX - OpenBSD OS/ABI header across all 7 OpenBSD architectures
OPENBSD_TRIPLES=(
    x86_64-unknown-openbsd
    aarch64-unknown-openbsd
    riscv64-unknown-openbsd
    armv7-unknown-openbsd
    powerpc64le-unknown-openbsd
    i386-unknown-openbsd
    sparc64-unknown-openbsd
)

for tr in "${OPENBSD_TRIPLES[@]}"; do
    obj="$TMPDIR_B/cabi_${tr}.o"
    if ! PIRC_BSD_CC="$CLANG" "$PIRC" --target="$tr" -O2 -c tests/bsd_exec/c_abi_check.pir -o "$obj" 2>"$TMPDIR_B/err.txt"; then
        echo "FAIL [$tr] compile c_abi_check.pir"
        cat "$TMPDIR_B/err.txt"
        FAIL=$((FAIL + 1))
        continue
    fi
    hdr="$("$READELF" -h "$obj")"
    if printf '%s\n' "$hdr" | grep -q "UNIX - OpenBSD"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [$tr] ELF OS/ABI is not UNIX - OpenBSD"
        printf '%s\n' "$hdr" | grep "OS/ABI" || true
        FAIL=$((FAIL + 1))
    fi
done

# 2. Verify native OpenBSD ELF TLS relocations across x86_64, aarch64, riscv64, sparc64
cat > "$TMPDIR_B/tls_bsd.pir" << 'EOF'
.target "x86_64-unknown-openbsd"
.tls @t_init, i32, align 4
    .i32 42
.enddata
.tls @t_zero, i32, align 4
    .zero
.enddata
.proc export @read_tls () : i32, cc "c", nounwind
entry:
    %p0 = addr @t_init
    %p1 = addr @t_zero
    %a = load.i32 %p0, align 4
    %b = load.i32 %p1, align 4
    %s = add.i32 %a, %b
    ret %s
.endproc
EOF

check_tls() {
    local tr="$1"
    local pat="$2"
    local obj="$TMPDIR_B/tls_${tr}.o"
    if ! PIRC_BSD_CC="$CLANG" "$PIRC" --target="$tr" -O2 -c "$TMPDIR_B/tls_bsd.pir" -o "$obj" 2>"$TMPDIR_B/err.txt"; then
        echo "FAIL [$tr] TLS compile"
        cat "$TMPDIR_B/err.txt"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ -z "$OBJDUMP" ]; then
        PASS=$((PASS + 1))
        return
    fi
    rel="$("$OBJDUMP" -r "$obj")"
    if printf '%s\n' "$rel" | grep -q "$pat"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [$tr] missing expected TLS relocation '$pat'"
        printf '%s\n' "$rel"
        FAIL=$((FAIL + 1))
    fi
}

if [ -z "$OBJDUMP" ]; then
    echo "SKIP [openbsd TLS] llvm-objdump not available; skipping ELF TLS relocation inspection (TLS compile checks still run)"
fi

check_tls "x86_64-unknown-openbsd"  "R_X86_64_TPOFF32"
check_tls "aarch64-unknown-openbsd" "R_AARCH64_TLSLE_ADD_TPREL_HI12"
check_tls "riscv64-unknown-openbsd" "R_RISCV_TPREL_HI20"
check_tls "sparc64-unknown-openbsd" "R_SPARC_TLS_LE_HIX22"

# 3. LIVE QEMU bidirectional Clang OpenBSD (-O2) <-> pirc C ABI conformance (riscv64-unknown-openbsd)
if [ -n "$QEMU_RV64" ] && [ -n "$LLD" ]; then
    "$CLANG" --target=riscv64-unknown-openbsd -march=rv64imafd -mabi=lp64d -fno-pic -c runtime/pir_rt_rv64.S -o "$TMPDIR_B/rv64_rt_s.o"
    "$CLANG" --target=riscv64-unknown-openbsd -march=rv64imafd -mabi=lp64d -mcmodel=medany -fno-pic -ffreestanding -fno-builtin -fno-stack-protector -fno-emulated-tls -O2 -c runtime/pir_rt_rv64.c -o "$TMPDIR_B/rv64_rt_c.o"
    "$CLANG" --target=riscv64-unknown-openbsd -march=rv64imafd -mabi=lp64d -mcmodel=medany -fno-pic -ffreestanding -fno-stack-protector -fno-emulated-tls -O2 -c tests/bsd_exec/c_abi_check.c -o "$TMPDIR_B/rv64_cabi_c.o"
    for opt in -O0 -O2; do
        "$PIRC" --target=riscv64-unknown-openbsd "$opt" -S tests/bsd_exec/c_abi_check.pir -o "$TMPDIR_B/rv64_cabi_${opt#-}.s"
        "$CLANG" --target=riscv64-unknown-openbsd -march=rv64imafd -mabi=lp64d -fno-pic -c "$TMPDIR_B/rv64_cabi_${opt#-}.s" -o "$TMPDIR_B/rv64_cabi_${opt#-}.o"
        "$LLD" -m elf64lriscv -T runtime/rv64_virt.ld -o "$TMPDIR_B/rv64_cabi_${opt#-}.elf" \
            "$TMPDIR_B/rv64_rt_s.o" "$TMPDIR_B/rv64_rt_c.o" "$TMPDIR_B/rv64_cabi_c.o" "$TMPDIR_B/rv64_cabi_${opt#-}.o"
        set +e
        "$QEMU_RV64" -machine virt -nographic -monitor none -bios none \
            -semihosting-config enable=on,target=native \
            -kernel "$TMPDIR_B/rv64_cabi_${opt#-}.elf" >"$TMPDIR_B/rv64.out" 2>"$TMPDIR_B/rv64.err"
        q_rc=$?
        set -e
        if [ "$q_rc" -eq 0 ]; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [riscv64-unknown-openbsd $opt] live QEMU bidirectional Clang C ABI (rc=$q_rc)"
            cat "$TMPDIR_B/rv64.out" "$TMPDIR_B/rv64.err"
            FAIL=$((FAIL + 1))
        fi
    done
fi

# 4. LIVE QEMU bidirectional Clang OpenBSD (-O2) <-> pirc C ABI conformance (powerpc64le-unknown-openbsd)
if [ -n "$QEMU_PPC64" ] && [ -n "$LLD" ]; then
    "$CLANG" --target=powerpc64le-unknown-openbsd -mcpu=pwr8 -fno-pic -c runtime/pir_rt_ppc64.S -o "$TMPDIR_B/ppc64_rt_s.o"
    "$CLANG" --target=powerpc64le-unknown-openbsd -mcpu=pwr8 -fno-pic -ffreestanding -fno-builtin -fno-stack-protector -fno-emulated-tls -O2 -c runtime/pir_rt_ppc64.c -o "$TMPDIR_B/ppc64_rt_c.o"
    "$CLANG" --target=powerpc64le-unknown-openbsd -mcpu=pwr8 -fno-pic -ffreestanding -fno-stack-protector -fno-emulated-tls -O2 -c tests/bsd_exec/c_abi_check.c -o "$TMPDIR_B/ppc64_cabi_c.o"
    for opt in -O0 -O2; do
        "$PIRC" --target=powerpc64le-unknown-openbsd "$opt" -S tests/bsd_exec/c_abi_check.pir -o "$TMPDIR_B/ppc64_cabi_${opt#-}.s"
        "$CLANG" --target=powerpc64le-unknown-openbsd -mcpu=pwr8 -fno-pic -c "$TMPDIR_B/ppc64_cabi_${opt#-}.s" -o "$TMPDIR_B/ppc64_cabi_${opt#-}.o"
        "$LLD" -T runtime/ppc64_pseries.ld -o "$TMPDIR_B/ppc64_cabi_${opt#-}.elf" \
            "$TMPDIR_B/ppc64_rt_s.o" "$TMPDIR_B/ppc64_rt_c.o" "$TMPDIR_B/ppc64_cabi_c.o" "$TMPDIR_B/ppc64_cabi_${opt#-}.o"
        "$PIR_TIMEOUT" --stdout "$TMPDIR_B/ppc64.out" --stderr /dev/null 15 \
            "$QEMU_PPC64" -M pseries -cpu power8 -nographic -monitor none -no-reboot -kernel "$TMPDIR_B/ppc64_cabi_${opt#-}.elf" || true
        if grep -q "<<PIR_EXIT:0>>" "$TMPDIR_B/ppc64.out"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [powerpc64le-unknown-openbsd $opt] live QEMU bidirectional Clang C ABI"
            cat "$TMPDIR_B/ppc64.out"
            FAIL=$((FAIL + 1))
        fi
    done
fi

# 5. Cross-compile & assemble representative interp_exec + hir_m4_exec + backend_stress on x86_64 & aarch64 OpenBSD
for pir in \
    tests/interp_exec/01_ret_const.pir \
    tests/interp_exec/16_atomics_and_cmpxchg.pir \
    tests/interp_exec/17_simd_v4f32_math.pir \
    tests/interp_exec/20_matmul_4x4_f32.pir \
    tests/interp_exec/25_ti3_128bit_div.pir \
    tests/hir_m4_exec/01_byval_copy_isolation.pir \
    tests/hir_m4_exec/05_exc_catch_payload.pir \
    tests/backend_stress/06_large_imm64_and_switch_table.pir \
    tests/backend_stress/11_r5_soundness_fixes.pir; do
    [ -f "$pir" ] || continue
    b="$(basename "$pir" .pir)"
    for tr in x86_64-unknown-openbsd aarch64-unknown-openbsd; do
        if PIRC_BSD_CC="$CLANG" "$PIRC" --target="$tr" -O2 -c "$pir" -o "$TMPDIR_B/${tr}_${b}.o" 2>"$TMPDIR_B/err.txt"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [$tr] compile $pir"
            cat "$TMPDIR_B/err.txt"
            FAIL=$((FAIL + 1))
        fi
    done
done

# 6. Determinism check across x86_64 & aarch64 OpenBSD
for tr in x86_64-unknown-openbsd aarch64-unknown-openbsd; do
    "$PIRC" --target="$tr" -O2 -S tests/bsd_exec/c_abi_check.pir -o "$TMPDIR_B/det1.s"
    "$PIRC" --target="$tr" -O2 -S tests/bsd_exec/c_abi_check.pir -o "$TMPDIR_B/det2.s"
    if cmp -s "$TMPDIR_B/det1.s" "$TMPDIR_B/det2.s"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [$tr] non-deterministic output"
        FAIL=$((FAIL + 1))
    fi
done

echo "=== OpenBSD Results: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
