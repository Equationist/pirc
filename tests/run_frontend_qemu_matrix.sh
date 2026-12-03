#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Live QEMU / Native Cross-Frontend x Cross-Architecture Execution Matrix Gate.
#
# Compiles a real algorithmic workload (recursive fib(7)=13 + loop sum(1..5)=15
# + 7*2=14 => exact exit code 42) from EVERY built frontend:
#   - slimcc-pir (C)
#   - zig-pir    (Zig)
#   - c3-pir     (C3)
#   - hare-pir   (Hare, 64-bit little-endian targets)
#   - blaise-pir (Blaise / Object Pascal)
#   - ada95-pir  (Ada 95)
# links each frontend's compiled code with a shared PIR main() caller + bare-metal
# startup runtime, and EXECUTES EVERY COMBO LIVE on QEMU (or native macOS/Rosetta2),
# verifying the exact return value 42!
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PIRC="${1:-$ROOT/build/pirc}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/pir_fe_qemu.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

CLANG=""
for cand in /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang; do
    if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then CLANG="$cand"; break; fi
done
LLD=""
for cand in /opt/homebrew/opt/llvm/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld /usr/local/opt/llvm@17/bin/ld.lld ld.lld; do
    if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then LLD="$cand"; break; fi
done

find_qemu() {
    local name="$1"
    for cand in "/opt/homebrew/bin/$name" "/usr/local/bin/$name" "$name"; do
        if command -v "$cand" >/dev/null 2>&1 || [ -x "$cand" ]; then
            echo "$cand"
            return 0
        fi
    done
    return 1
}

echo "=== PIR Live Frontend x Target QEMU Execution Matrix ==="
echo "  pirc:  $PIRC"
echo "  clang: ${CLANG:-none}"
echo "  lld:   ${LLD:-none}"

# ---------------------------------------------------------------------------
# 1. Generate test sources for all 6 frontends (all compute fe_compute(7, 5) == 42)
# ---------------------------------------------------------------------------
cat > "$TMP/fe.c" <<'EOF'
#if __SIZEOF_INT__ == 2
typedef long i32;
#else
typedef int i32;
#endif
static i32 fib(i32 n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}
i32 fe_compute(i32 a, i32 b) {
    i32 s = 0;
    for (i32 i = 1; i <= b; i++) s += i;
    return fib(a) + s + a * 2;
}
EOF

cat > "$TMP/fe.zig" <<'EOF'
fn fib(n: i32) i32 {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}
export fn fe_compute(a: i32, b: i32) i32 {
    var s: i32 = 0;
    var i: i32 = 1;
    while (i <= b) : (i += 1) {
        s += i;
    }
    return fib(a) + s + a * 2;
}
EOF

cat > "$TMP/fe.c3" <<'EOF'
module fe_q;
fn int fib(int n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}
fn int fe_compute(int a, int b) @export("fe_compute") {
    int s = 0;
    for (int i = 1; i <= b; i++) s += i;
    return fib(a) + s + a * 2;
}
EOF

cat > "$TMP/fe.ha" <<'EOF'
fn fib(n: i32) i32 = {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
};
export @symbol("fe_compute") fn fe_compute(a: i32, b: i32) i32 = {
    let s: i32 = 0;
    for (let i: i32 = 1; i <= b; i += 1) {
        s += i;
    };
    return fib(a) + s + a * 2;
};
EOF

cat > "$TMP/fe.pas" <<'EOF'
unit fe_mod;
interface
function fe_compute(a, b: Int32): Int32;
implementation
function fib(n: Int32): Int32;
begin
  if n <= 1 then Result := n
  else Result := fib(n - 1) + fib(n - 2);
end;
function fe_compute(a, b: Int32): Int32;
var
  s, i: Int32;
begin
  s := 0;
  for i := 1 to b do
    s := s + i;
  Result := fib(a) + s + a * 2;
end;
end.
EOF

cat > "$TMP/fe.adb" <<'EOF'
package Fe_Pkg is
   function Fe_Compute (A, B : Integer) return Integer;
   pragma Export (C, Fe_Compute, "fe_compute");
end Fe_Pkg;
package body Fe_Pkg is
   function Fib (N : Integer) return Integer is
   begin
      if N <= 1 then
         return N;
      else
         return Fib (N - 1) + Fib (N - 2);
      end if;
   end Fib;
   function Fe_Compute (A, B : Integer) return Integer is
      S : Integer := 0;
   begin
      for I in 1 .. B loop
         S := S + I;
      end loop;
      return Fib (A) + S + A * 2;
   end Fe_Compute;
end Fe_Pkg;
EOF

# Shared PIR main() callers
cat > "$TMP/main_std.pir" <<'EOF'
extern func @fe_compute(%a: i32, %b: i32) -> i32 cc "c"
export func @main() -> i32 cc "c" {
.entry:
    %r = call @fe_compute(7, 5)
    ret %r
}
EOF

cat > "$TMP/main_blaise.pir" <<'EOF'
extern func @fe_mod_fe_compute(%a: i32, %b: i32) -> i32 cc "c"
export func @TObject_Destroy(%self: ptr) -> void cc "c" {
.entry:
    ret
}
export func @TObject_ToString(%self: ptr) -> ptr cc "c" {
.entry:
    %z = const.ptr null
    ret %z
}
export func @TObject_AfterConstruction(%self: ptr) -> void cc "c" {
.entry:
    ret
}
export func @main() -> i32 cc "c" {
.entry:
    %r = call @fe_mod_fe_compute(7, 5)
    ret %r
}
EOF

cat > "$TMP/main_ada95.pir" <<'EOF'
export @__ada_atc_active = global i32 = 0, align 4
export func @__ada_atc_check() -> void cc "c" {
.entry:
    ret
}
extern func @fe_compute(%a: i32, %b: i32) -> i32 cc "c"
export func @main() -> i32 cc "c" {
.entry:
    %r = call @fe_compute(7, 5)
    ret %r
}
EOF

# ---------------------------------------------------------------------------
# 2. Build tiny helper assemblers/linkers (s390x, sparc32, m68k, xtensa)
# ---------------------------------------------------------------------------
S390_LD="$TMP/s390x_ld"
SPARC32_LD="$TMP/sparc32_ld"
M68K_AS="$TMP/m68k_as"
XT_ASLD="$TMP/xtensa_as_ld"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 "$ROOT/tests/s390x_exec/s390x_ld.c" -o "$S390_LD"
cc -std=c99 -O2 "$ROOT/tests/sparc32_exec/sparc32_ld.c" -o "$SPARC32_LD"
cc -std=c99 -O2 "$ROOT/tests/m68k_exec/m68k_as.c" -o "$M68K_AS"
cc -std=c99 -O2 "$ROOT/tests/xtensa_exec/xtensa_as_ld.c" -o "$XT_ASLD"

# Build Windows PE/COFF live in-memory loaders (x86_64 via Rosetta 2, aarch64 native)
WIN_X64_RUN="$TMP/win64_coff_run"
WIN_A64_RUN="$TMP/win64_a64_coff_run"
cc -arch x86_64 -std=c99 -O2 "$ROOT/tests/windows_exec/win64_coff_run.c" -o "$WIN_X64_RUN" -lm
cc -arch arm64  -std=c99 -O2 "$ROOT/tests/windows_exec/win64_a64_coff_run.c" -o "$WIN_A64_RUN" -lm

# Build SPARC64 sun4u PROM trampoline
SPARC64_BOOT=""
if [ -n "$CLANG" ] && [ -n "$LLD" ]; then
    cat > "$TMP/sparc64_boot.S" << 'EOF'
    .section .text.boot, "ax", @progbits
    .globl _boot
_boot:
    .org 0x20
    sethi %hi(0x00100000), %g1
    jmpl  %g1, %g0
    nop
EOF
    cat > "$TMP/sparc64_boot.ld" << 'EOF'
ENTRY(_boot)
SECTIONS { . = 0x1fff0000000; .text : { *(.text.boot) } }
EOF
    "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$TMP/sparc64_boot.S" -o "$TMP/sparc64_boot.o"
    "$LLD" -T "$TMP/sparc64_boot.ld" --oformat=binary "$TMP/sparc64_boot.o" -o "$TMP/sparc64_boot.bin"
    SPARC64_BOOT="$TMP/sparc64_boot.bin"
fi

# ---------------------------------------------------------------------------
# 3. Compile frontend source -> target assembly (-O2 -S)
# ---------------------------------------------------------------------------
compile_fe_asm() {
    local fe="$1" tgt="$2" out_s="$3"
    case "$fe" in
        slimcc)
            PIRC="$PIRC" "$ROOT/frontends/slimcc-pir/slimcc-pir" --target="$tgt" -O2 -S "$TMP/fe.c" -o "$out_s" ;;
        zig)
            PIRC="$PIRC" "$ROOT/frontends/zig-pir/bin/zig-pir" --target="$tgt" -O2 -S "$TMP/fe.zig" -o "$out_s" ;;
        c3)
            PIRC="$PIRC" "$ROOT/frontends/c3-pir/bin/c3-pir" --no-stdlib --no-entry --target="$tgt" -O2 -S "$TMP/fe.c3" -o "$out_s" ;;
        hare)
            PIRC="$PIRC" "$ROOT/frontends/hare-pir/bin/hare-pir" --no-main-wrapper --target="$tgt" -O2 -S "$TMP/fe.ha" -o "$out_s" ;;
        blaise)
            PIRC="$PIRC" "$ROOT/frontends/blaise-pir/bin/blaise-pir" --target="$tgt" -O2 -S "$TMP/fe.pas" -o "$out_s" ;;
        ada95)
            PIRC="$PIRC" "$ROOT/frontends/ada95-pir/ada95-pir" --no-checks --target="$tgt" -O2 -S "$TMP/fe.adb" -o "$out_s" ;;
        *) return 1 ;;
    esac
}

# ---------------------------------------------------------------------------
# 4. QEMU runner helpers
# ---------------------------------------------------------------------------
run_pir_exit_cmd() {
    local raw="$TMP/qemu_raw.out"
    rm -f "$raw"
    python3 -c '
import subprocess, sys
with open(sys.argv[1], "wb") as fo, open(sys.argv[2], "wb") as fe:
    try:
        subprocess.run(sys.argv[3:], stdout=fo, stderr=fe, timeout=15)
    except subprocess.TimeoutExpired:
        pass
' "$raw" "$TMP/qemu.err" "$@" || true
    if grep -q "<<PIR_EXIT:[0-9][0-9]*>>" "$raw" 2>/dev/null; then
        sed -n 's/.*<<PIR_EXIT:\([0-9][0-9]*\)>>.*/\1/p' "$raw" | tail -n 1
    else
        echo "255"
    fi
}

run_semihost_cmd() {
    python3 -c '
import subprocess, sys
try:
    r = subprocess.run(sys.argv[1:], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
    print(r.returncode)
except subprocess.TimeoutExpired:
    print(255)
' "$@"
}

# ---------------------------------------------------------------------------
# 5. Per-architecture runtime cache + link + execute -> prints exit code
# ---------------------------------------------------------------------------
build_rt_once() {
    local key="$1"
    [ -f "$TMP/rt_${key}.ready" ] && return 0
    case "$key" in
        rv64)
            "$CLANG" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -fno-pic -c "$ROOT/runtime/pir_rt_rv64.S" -o "$TMP/rt_rv64_s.o" &&
            "$CLANG" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -mcmodel=medany -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_rv64.c" -o "$TMP/rt_rv64_c.o" ;;
        rv32)
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -c "$ROOT/runtime/pir_rt_rv32.S" -o "$TMP/rt_rv32_s.o" &&
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -ffreestanding -O2 -c "$ROOT/runtime/pir_rt_rv32.c" -o "$TMP/rt_rv32_c.o" ;;
        i386)
            "$CLANG" --target=i386-unknown-elf -march=pentium4 -c "$ROOT/runtime/pir_rt_i386.S" -o "$TMP/rt_i386_s.o" &&
            "$CLANG" --target=i386-unknown-elf -march=pentium4 -ffreestanding -O2 -c "$ROOT/runtime/pir_rt_i386.c" -o "$TMP/rt_i386_c.o" ;;
        ppc64)
            "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -c "$ROOT/runtime/pir_rt_ppc64.S" -o "$TMP/rt_ppc64_s.o" &&
            "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_ppc64.c" -o "$TMP/rt_ppc64_c.o" ;;
        ppc32)
            "$CLANG" --target=powerpc-unknown-elf -c "$ROOT/runtime/pir_rt_ppc32.S" -o "$TMP/rt_ppc32_s.o" &&
            "$CLANG" --target=powerpc-unknown-elf -ffreestanding -O2 -c "$ROOT/runtime/pir_rt_ppc32.c" -o "$TMP/rt_ppc32_c.o" ;;
        arm32)
            "$CLANG" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -c "$ROOT/runtime/pir_rt_arm32.S" -o "$TMP/rt_arm32_s.o" &&
            "$CLANG" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -mtp=cp15 -ftls-model=local-exec -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_arm32.c" -o "$TMP/rt_arm32_c.o" ;;
        thumb2)
            "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$TMP/rt_thumb2_s.o" &&
            "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb2.c" -o "$TMP/rt_thumb2_c.o" ;;
        thumb1)
            "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_thumb1.S" -o "$TMP/rt_thumb1_s.o" &&
            "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb1.c" -o "$TMP/rt_thumb1_c.o" ;;
        mips64)
            "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips64.S" -o "$TMP/rt_mips64_s.o" &&
            "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips64.c" -o "$TMP/rt_mips64_c.o" ;;
        mips64el)
            "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips64.S" -o "$TMP/rt_mips64el_s.o" &&
            "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips64.c" -o "$TMP/rt_mips64el_c.o" ;;
        mips32)
            "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips32.S" -o "$TMP/rt_mips32_s.o" &&
            "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips32.c" -o "$TMP/rt_mips32_c.o" ;;
        mips32el)
            "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips32.S" -o "$TMP/rt_mips32el_s.o" &&
            "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips32.c" -o "$TMP/rt_mips32el_c.o" ;;
        sparc64)
            "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$ROOT/runtime/pir_rt_sparc64.S" -o "$TMP/rt_sparc64_s.o" &&
            "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -ffreestanding -fno-pic -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_sparc64.c" -o "$TMP/rt_sparc64_c.o" ;;
        sparc32)
            "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$ROOT/runtime/pir_rt_sparc32.S" -o "$TMP/rt_sparc32_s.o" &&
            "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -ffreestanding -fno-pic -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_sparc32.c" -o "$TMP/rt_sparc32_c.o" ;;
        s390x)
            "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$ROOT/runtime/pir_rt_s390x.S" -o "$TMP/rt_s390x_s.o" &&
            "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_s390x.c" -o "$TMP/rt_s390x_c.o" ;;
        loongarch64)
            "$CLANG" --target=loongarch64-unknown-elf -mabi=lp64d -fno-pic -c "$ROOT/runtime/pir_rt_loongarch64.S" -o "$TMP/rt_la64_s.o" &&
            "$CLANG" --target=loongarch64-unknown-elf -mabi=lp64d -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_loongarch64.c" -o "$TMP/rt_la64_c.o" ;;
        m68k)
            "$PIRC" --target=m68k-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_m68k.pir" -o "$TMP/rt_m68k_pir.s" ;;
        xtensa)
            "$PIRC" --target=xtensa-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa.pir" -o "$TMP/rt_xtensa_pir.s" &&
            "$PIRC" --target=xtensa-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$TMP/rt_xtensa_sf.s" ;;
        avr)
            "$CLANG" --target=avr -mmcu=atmega1280 -DPIR_AVR_MAIN_I32 -c "$ROOT/runtime/pir_rt_avr.S" -o "$TMP/rt_avr_s.o" &&
            "$CLANG" --target=avr -mmcu=atmega1280 -mdouble=64 -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_avr.c" -o "$TMP/rt_avr_c.o" ;;
    esac || return 1
    touch "$TMP/rt_${key}.ready"
}

run_combo() {
    local key="$1" tgt="$2" fe="$3"
    local main_pir="$TMP/main_std.pir"
    [ "$fe" = "blaise" ] && main_pir="$TMP/main_blaise.pir"
    [ "$fe" = "ada95" ]  && main_pir="$TMP/main_ada95.pir"

    local fe_s="$TMP/work_fe.s"
    local main_s="$TMP/work_main.s"
    local fe_o="$TMP/work_fe.o"
    local main_o="$TMP/work_main.o"
    local elf="$TMP/work.elf"
    rm -f "$fe_s" "$main_s" "$fe_o" "$main_o" "$elf" "$TMP/err.txt"

    if ! compile_fe_asm "$fe" "$tgt" "$fe_s" >"$TMP/err.txt" 2>&1; then
        echo "FE_FAIL"; return 1
    fi
    if ! "$PIRC" --target="$tgt" -O2 -S "$main_pir" -o "$main_s" >>"$TMP/err.txt" 2>&1; then
        echo "MAIN_FAIL"; return 1
    fi

    local rc="255"
    case "$key" in
        macos_arm64)
            cc -arch arm64 "$main_s" "$fe_s" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            "$elf"; rc=$? ;;
        macos_x64)
            cc -arch x86_64 "$main_s" "$fe_s" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            "$elf"; rc=$? ;;
        win_x64)
            "$CLANG" --target=x86_64-pc-windows-msvc -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=x86_64-pc-windows-msvc -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" || { echo "ASM_FAIL"; return 1; }
            "$WIN_X64_RUN" "$main_o" "$fe_o" >/dev/null 2>>"$TMP/err.txt"; rc=$? ;;
        win_arm64)
            "$CLANG" --target=aarch64-pc-windows-msvc -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=aarch64-pc-windows-msvc -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" || { echo "ASM_FAIL"; return 1; }
            "$WIN_A64_RUN" "$main_o" "$fe_o" >/dev/null 2>>"$TMP/err.txt"; rc=$? ;;
        rv64)
            build_rt_once rv64 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -m elf64lriscv -T "$ROOT/runtime/rv64_virt.ld" "$TMP/rt_rv64_s.o" "$TMP/rt_rv64_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_semihost_cmd "$(find_qemu qemu-system-riscv64)" -machine virt -nographic -monitor none -bios none -semihosting-config enable=on,target=native -kernel "$elf")" ;;
        rv32)
            build_rt_once rv32 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -m elf32lriscv -T "$ROOT/runtime/rv32_virt.ld" "$TMP/rt_rv32_s.o" "$TMP/rt_rv32_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_semihost_cmd "$(find_qemu qemu-system-riscv32)" -machine virt -nographic -monitor none -bios none -semihosting-config enable=on,target=native -kernel "$elf")" ;;
        i386)
            build_rt_once i386 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=i386-unknown-elf -march=pentium4 -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=i386-unknown-elf -march=pentium4 -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -m elf_i386 -T "$ROOT/runtime/i386_mb.ld" "$TMP/rt_i386_s.o" "$TMP/rt_i386_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rm -f "$TMP/i386.out" "$TMP/i386.rc"
            "$(find_qemu qemu-system-i386)" -cpu max -m 32M -display none -monitor none -serial none -nic none \
                -chardev "file,id=pout,path=$TMP/i386.out" -device isa-debugcon,iobase=0xe9,chardev=pout \
                -chardev "file,id=prc,path=$TMP/i386.rc"   -device isa-debugcon,iobase=0xea,chardev=prc \
                -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot -kernel "$elf" >/dev/null 2>&1 || true
            [ -s "$TMP/i386.rc" ] && rc="$(od -An -tu1 "$TMP/i386.rc" | tr -d ' \n')" ;;
        ppc64)
            build_rt_once ppc64 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/ppc64_pseries.ld" "$TMP/rt_ppc64_s.o" "$TMP/rt_ppc64_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-ppc64)" -M pseries,x-vof=on -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        ppc32)
            build_rt_once ppc32 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=powerpc-unknown-elf -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=powerpc-unknown-elf -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -m elf32ppc -T "$ROOT/runtime/ppc32_bamboo.ld" "$TMP/rt_ppc32_s.o" "$TMP/rt_ppc32_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rm -f "$TMP/ppc32.ec"
            "$(find_qemu qemu-system-ppc)" -M bamboo -display none -no-reboot -bios none \
                -serial null -serial "file:$TMP/ppc32.ec" -kernel "$elf" >/dev/null 2>&1 || true
            [ -s "$TMP/ppc32.ec" ] && rc="$(od -An -tu1 -N1 "$TMP/ppc32.ec" | tr -d ' \t\n')" ;;
        arm32)
            build_rt_once arm32 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/arm32_virt.ld" "$TMP/rt_arm32_s.o" "$main_o" "$fe_o" "$TMP/rt_arm32_c.o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_semihost_cmd "$(find_qemu qemu-system-arm)" -M virt -cpu cortex-a15 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")" ;;
        thumb2)
            build_rt_once thumb2 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/thumb2_mps2_an500.ld" "$TMP/rt_thumb2_s.o" "$main_o" "$fe_o" "$TMP/rt_thumb2_c.o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_semihost_cmd "$(find_qemu qemu-system-arm)" -M mps2-an500 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")" ;;
        thumb1)
            build_rt_once thumb1 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/cortex_m0.ld" "$TMP/rt_thumb1_s.o" "$main_o" "$fe_o" "$TMP/rt_thumb1_c.o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_semihost_cmd "$(find_qemu qemu-system-arm)" -M microbit -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")" ;;
        mips64)
            build_rt_once mips64 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/mips64_malta.ld" "$TMP/rt_mips64_s.o" "$TMP/rt_mips64_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-mips64)" -M malta -cpu MIPS64R2-generic -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        mips64el)
            build_rt_once mips64el 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/mips64_malta.ld" "$TMP/rt_mips64el_s.o" "$TMP/rt_mips64el_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-mips64el)" -M malta -cpu MIPS64R2-generic -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        mips32)
            build_rt_once mips32 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/mips32_malta.ld" "$TMP/rt_mips32_s.o" "$TMP/rt_mips32_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-mips)" -M malta -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        mips32el)
            build_rt_once mips32el 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/mips32_malta.ld" "$TMP/rt_mips32el_s.o" "$TMP/rt_mips32el_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-mipsel)" -M malta -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        sparc64)
            build_rt_once sparc64 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/sparc64_sun4u.ld" "$TMP/rt_sparc64_s.o" "$TMP/rt_sparc64_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-sparc64)" -M sun4u -nographic -monitor none -no-reboot -bios "$SPARC64_BOOT" -device "loader,file=$elf")" ;;
        sparc32)
            build_rt_once sparc32 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$SPARC32_LD" -o "$elf" "$TMP/rt_sparc32_s.o" "$TMP/rt_sparc32_c.o" "$main_o" "$fe_o" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-sparc)" -M leon3_generic -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        s390x)
            build_rt_once s390x 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$S390_LD" -o "$elf" "$TMP/rt_s390x_s.o" "$TMP/rt_s390x_c.o" "$main_o" "$fe_o" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-s390x)" -M s390-ccw-virtio -cpu max -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        loongarch64)
            build_rt_once loongarch64 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=loongarch64-unknown-elf -mabi=lp64d -fno-pic -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=loongarch64-unknown-elf -mabi=lp64d -fno-pic -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/loongarch64_virt.ld" "$TMP/rt_la64_s.o" "$TMP/rt_la64_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-loongarch64)" -M virt -nographic -monitor none -no-reboot -kernel "$elf")" ;;
        m68k)
            build_rt_once m68k 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$M68K_AS" -o "$elf" "$ROOT/runtime/pir_rt_m68k.S" "$TMP/rt_m68k_pir.s" "$main_s" "$fe_s" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_pir_exit_cmd "$(find_qemu qemu-system-m68k)" -M virt -cpu m68040 -m 32M -nographic -monitor none -kernel "$elf")" ;;
        xtensa)
            build_rt_once xtensa 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$XT_ASLD" -o "$elf" "$ROOT/runtime/pir_rt_xtensa.S" "$TMP/rt_xtensa_pir.s" "$TMP/rt_xtensa_sf.s" "$main_s" "$fe_s" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(run_semihost_cmd "$(find_qemu qemu-system-xtensa)" -M sim -cpu dc232b -nographic -monitor none -semihosting -kernel "$elf")" ;;
        avr)
            build_rt_once avr 2>>"$TMP/err.txt" || { echo "RT_FAIL"; return 1; }
            "$CLANG" --target=avr -mmcu=atmega1280 -c "$main_s" -o "$main_o" 2>>"$TMP/err.txt" &&
            "$CLANG" --target=avr -mmcu=atmega1280 -c "$fe_s" -o "$fe_o" 2>>"$TMP/err.txt" &&
            "$LLD" -T "$ROOT/runtime/avr_mega1280.ld" "$TMP/rt_avr_s.o" "$TMP/rt_avr_c.o" "$main_o" "$fe_o" -o "$elf" 2>>"$TMP/err.txt" || { echo "LINK_FAIL"; return 1; }
            rc="$(python3 - "$(find_qemu qemu-system-avr)" "$elf" "$TMP/avr.out" "$TMP/avr.ec" <<'PY'
import os, subprocess, sys, time
qemu, elf, out_f, ec_f = sys.argv[1:5]
for f in (out_f, ec_f):
    if os.path.exists(f): os.remove(f)
p = subprocess.Popen([qemu, "-M", "mega", "-display", "none", "-no-reboot",
    "-serial", "file:" + out_f, "-serial", "file:" + ec_f, "-bios", elf],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
t0 = time.time(); ec = 255
while time.time() - t0 < 8.0:
    if os.path.exists(ec_f) and os.path.getsize(ec_f) > 0:
        time.sleep(0.008)
        with open(ec_f, "rb") as fh: ec = fh.read(1)[0]
        break
    time.sleep(0.004)
p.kill(); p.wait(); print(ec)
PY
            )" ;;
    esac
    echo "$rc"
    [ "$rc" = "42" ]
}

# ---------------------------------------------------------------------------
# 6. Target table: key | canonical PIR triple | 64-bit LE flag (for Hare)
# ---------------------------------------------------------------------------
TARGETS=(
    "macos_arm64|aarch64-apple-darwin|1"
    "macos_x64|x86_64-apple-darwin|1"
    "win_arm64|aarch64-pc-windows-msvc|1"
    "win_x64|x86_64-pc-windows-msvc|1"
    "rv64|riscv64-unknown-linux-gnu|1"
    "rv64|riscv64-unknown-freebsd|1"
    "rv64|riscv64-unknown-openbsd|1"
    "rv64|riscv64-unknown-netbsd|1"
    "rv32|riscv32-unknown-elf|0"
    "i386|i386-unknown-linux-gnu|0"
    "ppc64|powerpc64le-unknown-linux-gnu|1"
    "ppc64|powerpc64le-unknown-freebsd|1"
    "ppc32|powerpc-unknown-linux-gnu|0"
    "arm32|armv7-unknown-linux-gnueabihf|0"
    "thumb2|thumbv7em-none-eabihf|0"
    "thumb1|thumbv6m-none-eabi|0"
    "mips64|mips64-unknown-linux-gnuabi64|0"
    "mips64el|mips64el-unknown-linux-gnuabi64|1"
    "mips32|mips-unknown-linux-gnu|0"
    "mips32el|mipsel-unknown-linux-gnu|0"
    "sparc64|sparc64-unknown-linux-gnu|0"
    "sparc64|sparc64-unknown-openbsd|0"
    "sparc32|sparc-unknown-linux-gnu|0"
    "s390x|s390x-unknown-linux-gnu|0"
    "loongarch64|loongarch64-unknown-linux-gnu|1"
    "m68k|m68k-unknown-linux-gnu|0"
    "m68k|m68k-unknown-netbsd|0"
    "xtensa|xtensa-unknown-elf|0"
    "avr|avr-unknown-elf|0"
)

FRONTENDS=()
[ -x "$ROOT/frontends/slimcc-pir/slimcc-pir" ] && FRONTENDS+=("slimcc")
[ -x "$ROOT/frontends/zig-pir/bin/zig-pir" ] && FRONTENDS+=("zig")
[ -x "$ROOT/frontends/c3-pir/bin/c3-pir" ] && FRONTENDS+=("c3")
[ -x "$ROOT/frontends/hare-pir/bin/hare-pir" ] && FRONTENDS+=("hare")
[ -x "$ROOT/frontends/blaise-pir/bin/blaise-pir" ] && FRONTENDS+=("blaise")
[ -x "$ROOT/frontends/ada95-pir/ada95-pir" ] && [ -x "$ROOT/frontends/ada95-pir/bin/ada95c" ] && FRONTENDS+=("ada95")

PASS=0
FAIL=0
SKIP=0
FAIL_DETAILS=""

printf "\n%-34s" "TARGET"
for fe in "${FRONTENDS[@]}"; do printf " %-8s" "$fe"; done
printf "\n"
printf "%-34s" "----------------------------------"
for fe in "${FRONTENDS[@]}"; do printf " %-8s" "--------"; done
printf "\n"

for entry in "${TARGETS[@]}"; do
    IFS='|' read -r key tgt is64le <<< "$entry"
    printf "%-34s" "$tgt"
    for fe in "${FRONTENDS[@]}"; do
        if [ "$fe" = "hare" ] && [ "$is64le" = "0" ]; then
            printf " %-8s" "n/a"
            SKIP=$((SKIP + 1))
            continue
        fi
        res="$(run_combo "$key" "$tgt" "$fe")"
        if [ "$res" = "42" ]; then
            printf " %-8s" "PASS(42)"
            PASS=$((PASS + 1))
        else
            printf " %-8s" "FAIL($res)"
            FAIL=$((FAIL + 1))
            err_snip="$(head -n 3 "$TMP/err.txt" 2>/dev/null | tr '\n' ' ')"
            FAIL_DETAILS="${FAIL_DETAILS}\n  FAIL [$fe @ $tgt] -> $res : $err_snip"
        fi
    done
    printf "\n"
done

echo ""
if [ -n "$FAIL_DETAILS" ]; then
    echo "Failure details:"
    printf "%b\n" "$FAIL_DETAILS"
    echo ""
fi
echo "[frontend-qemu-matrix] Summary: $PASS passed, $FAIL failed, $SKIP n/a (Hare 64-bit LE only)"
[ "$FAIL" -eq 0 ]
