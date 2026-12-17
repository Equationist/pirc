#!/usr/bin/env bash
# Cross-target Arch x OS matrix gate for pirc
# Verifies:
#   1. Rejection of invalid / non-existent Arch x OS combinations
#   2. Normalization of musl, versioned BSD/Darwin, Windows MinGW, and MCU shorthands
#   3. HIR -> LIR -> Assembly (-O0 and -O2) across ALL canonical targets in --list-targets
#   4. Native & cross object emission (-c) on representative OS/object formats
#   5. Cross-target compilation across all built frontends via --print-target-info
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PIRC="${1:-$ROOT/build/pirc}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/pir_target_matrix.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); }
fail() { echo "  FAIL: $1"; FAIL=$((FAIL + 1)); }

echo "=== PIR Cross-Target Arch x OS Matrix Gate ($PIRC) ==="

# 1. Negative target validation (bare-metal MCUs must reject hosted OSes, invalid OSes rejected)
echo "[1/5] Checking invalid Arch x OS rejections..."
INVALID_TRIPLES=(
  "avr-unknown-linux-gnu"
  "avr-apple-darwin"
  "msp430-unknown-linux-gnu"
  "pic18-pc-windows-msvc"
  "pic16-unknown-freebsd"
  "i8051-unknown-netbsd"
  "z80-unknown-linux-gnu"
  "stm8-unknown-linux-gnu"
  "mos6502-unknown-linux-gnu"
  "mos65c02-unknown-freebsd"
  "mos65816-pc-windows-msvc"
  "thumbv6m-unknown-linux-gnu"
  "sparc64-apple-darwin"
  "riscv64-pc-windows-msvc"
  "s390x-unknown-freebsd"
  "x86_64-unknown-solaris"
  "aarch64-unknown-unknown"
  "x86_64-unknown-wasi"
  "wasm64-unknown-linux-gnu"
  "x86_64"
  "bogus-triple"
)
for t in "${INVALID_TRIPLES[@]}"; do
  if "$PIRC" --target="$t" --print-target-info >/dev/null 2>&1; then
    fail "invalid triple unexpectedly accepted: $t"
  else
    ok
  fi
done
echo "  PASS: ${#INVALID_TRIPLES[@]} invalid triples rejected"

# 2. Alias, musl, versioned OS, and bare-metal shorthand checks
echo "[2/5] Checking alias, musl, versioned OS, and shorthand target info..."
check_info() {
  local triple="$1"; shift
  local out
  if ! out=$("$PIRC" --target="$triple" --print-target-info 2>&1); then
    fail "print-target-info failed for $triple: $out"
    return
  fi
  local expect
  for expect in "$@"; do
    if ! printf '%s\n' "$out" | grep -qx "$expect"; then
      fail "$triple missing '$expect'"
      return
    fi
  done
  ok
}

check_info "arm64-apple-darwin24.1"      "triple=aarch64-apple-darwin" "os=macos" "obj_format=macho" "pal=posix" "sym_prefix=_" "c_long_bytes=8"
check_info "x86_64-linux-musl"           "triple=x86_64-unknown-linux-musl" "os=linux" "abi=musl" "obj_format=elf" "pal=posix" "va_list_size=24"
check_info "aarch64-linux-musl"          "triple=aarch64-unknown-linux-musl" "os=linux" "abi=musl" "va_list_size=32"
check_info "x86_64-w64-mingw32"          "triple=x86_64-pc-windows-gnu" "os=windows" "obj_format=coff" "pal=win32" "c_long_bytes=4" "va_list_size=8"
check_info "aarch64-windows-msvc"        "triple=aarch64-pc-windows-msvc" "os=windows" "obj_format=coff" "pal=win32" "c_long_bytes=4" "va_list_size=8"
check_info "amd64-unknown-freebsd14.1"   "triple=x86_64-unknown-freebsd" "os=freebsd" "obj_format=elf" "pal=posix"
check_info "arm64-unknown-openbsd7.6"    "triple=aarch64-unknown-openbsd" "os=openbsd" "obj_format=elf" "pal=posix"
check_info "x86_64-unknown-netbsd10.0"   "triple=x86_64-unknown-netbsd" "os=netbsd" "obj_format=elf" "pal=posix"
check_info "x86_64-unknown-dragonfly6.4" "triple=x86_64-unknown-dragonfly" "os=dragonfly" "obj_format=elf" "pal=posix"
check_info "x86_64-unknown-elf"          "triple=x86_64-unknown-elf" "os=baremetal" "obj_format=elf" "pal=baremetal"
check_info "aarch64-none-elf"            "triple=aarch64-unknown-elf" "os=baremetal" "obj_format=elf" "pal=baremetal"
check_info "riscv64-unknown-netbsd"      "triple=riscv64-unknown-netbsd" "os=netbsd" "ptr_bytes=8" "endian=little"
check_info "m68k-unknown-netbsd"         "triple=m68k-unknown-netbsd" "os=netbsd" "ptr_bytes=4" "endian=big"
check_info "sparc64-unknown-netbsd"      "triple=sparc64-unknown-netbsd" "os=netbsd" "ptr_bytes=8" "endian=big"
check_info "mipsel-unknown-netbsd"       "triple=mipsel-unknown-netbsd" "os=netbsd" "ptr_bytes=4" "endian=little"
check_info "cortex-m0"                   "triple=thumbv6m-none-eabi" "os=baremetal" "ptr_bytes=4" "has_hw_fp=0"
check_info "avr"                         "triple=avr-unknown-elf" "os=baremetal" "ptr_bytes=2" "ptr_align=1" "c_int_bytes=2"
check_info "i8051"                       "triple=i8051-unknown-elf" "os=baremetal" "ptr_bytes=2" "c_int_bytes=2"
check_info "z80"                         "triple=z80-unknown-elf" "os=baremetal" "ptr_bytes=2" "c_int_bytes=2"
check_info "stm8"                        "triple=stm8-unknown-elf" "os=baremetal" "ptr_bytes=2" "endian=big" "c_int_bytes=2" "has_hw_div=1"
check_info "mos6502"                     "triple=mos6502-unknown-elf" "os=baremetal" "ptr_bytes=2" "endian=little" "c_int_bytes=2"
check_info "mos65c02"                    "triple=mos65c02-unknown-elf" "os=baremetal" "ptr_bytes=2" "endian=little" "c_int_bytes=2"
check_info "mos65816"                    "triple=mos65816-unknown-elf" "os=baremetal" "ptr_bytes=2" "endian=little" "c_int_bytes=2"
check_info "wasm32"                      "triple=wasm32-unknown-unknown" "os=baremetal" "obj_format=wasm" "ptr_bytes=4" "endian=little"
check_info "wasm32-wasi"                 "triple=wasm32-unknown-wasi" "os=wasi" "abi=wasip1" "obj_format=wasm" "pal=wasi" "ptr_bytes=4" "endian=little"
check_info "wasm64"                      "triple=wasm64-unknown-unknown" "os=baremetal" "obj_format=wasm" "ptr_bytes=8" "va_list_size=8" "endian=little"
check_info "wasm64-unknown-wasip1"       "triple=wasm64-unknown-wasi" "os=wasi" "abi=wasip1" "obj_format=wasm" "pal=wasi" "ptr_bytes=8" "va_list_size=8" "endian=little"
if "$PIRC" --target=x86_64-unknown-linux-gnu --caps=x86-64-v3 --print-target-info | grep -q '^max_simd_bits=256$' && \
   "$PIRC" --target=x86_64-unknown-linux-gnu --caps=x86-64-v3 --print-target-info | grep -q '^has_hw_fma=1$' && \
   "$PIRC" --target=x86_64-unknown-linux-gnu --caps=x86-64-v3 --print-target-info | grep -q '^has_hw_vec_fma=1$' && \
   "$PIRC" --target=x86_64-unknown-linux-gnu --caps=x86-64-v3 --print-target-info | grep -q '^has_bmi2=1$' && \
   "$PIRC" --target=x86_64-unknown-linux-gnu --caps=avx512 --print-target-info | grep -q '^max_simd_bits=512$' && \
   "$PIRC" --target=x86_64-unknown-linux-gnu --caps=avx2,fma,bmi2 --print-target-info | grep -q '^has_bmi2=1$' && \
   "$PIRC" --target=aarch64-unknown-linux-gnu --print-target-info | grep -q '^has_hw_vec_fma=1$' && \
   "$PIRC" --target=riscv64-unknown-linux-gnu --caps=rvv --print-target-info | grep -q '^max_simd_bits=128$' && \
   "$PIRC" --target=riscv64-unknown-linux-gnu --caps=rvv256 --print-target-info | grep -q '^max_simd_bits=256$' && \
   "$PIRC" --target=riscv64-unknown-linux-gnu --caps=rvv512 --print-target-info | grep -q '^max_simd_bits=512$' && \
   "$PIRC" --target=riscv64-unknown-linux-gnu --caps=rvv512 --print-target-info | grep -q '^has_hw_vec_fma=1$'; then
  ok
else
  fail "capability profile metadata (x86-64-v3 / avx512 / aarch64 / rvv256 / rvv512)"
fi
echo "  PASS: alias/musl/BSD/Windows/baremetal/caps metadata verified"

# 3. Portable PIR HIR -> LIR -> Assembly across ALL canonical targets (-O0 and -O2)
cat << 'EOF' > "$TMP/portable.pir"
.target "x86_64-unknown-linux-gnu"

.type @Pair, struct
    .field i32
    .field i32
.endtype

.data @g_seed, i32, align 4
    .i32 7
.enddata

.proc @helper (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %sum = add.i32 %a, %b
    %prod = mul.i32 %sum, 3
    %cmp = cmp_gt_s.i32 %prod, 20
    br %cmp, big, small
big:
    %r1 = sub.i32 %prod, 5
    ret %r1
small:
    %r2 = add.i32 %prod, 1
    ret %r2
.endproc

.proc export @compute (%n: i32) : i32, cc "c", nounwind
entry:
    %p = alloca @Pair
    %gp = addr @g_seed
    %g = load.i32 %gp, align 4
    %f0 = field_ptr @Pair, %p, 0
    store.i32 %g, %f0, align 4
    %f1 = field_ptr @Pair, %p, 1
    store.i32 %n, %f1, align 4
    %v0 = load.i32 %f0, align 4
    %v1 = load.i32 %f1, align 4
    %acc0 = call @helper(%v0, %v1)
    switch.i32 %n, sw_def
        .case 0, sw0
        .case 1, sw1
        .case 2, sw2
    .endswitch
sw0:
    ret %acc0
sw1:
    %a1 = add.i32 %acc0, 10
    ret %a1
sw2:
    %a2 = add.i32 %acc0, 20
    ret %a2
sw_def:
    %ad = xor.i32 %acc0, 1
    ret %ad
.endproc
EOF

echo "[3/5] Compiling portable PIR across all targets from --list-targets (-O0 & -O2)..."
TARGET_COUNT=0
while IFS= read -r tgt; do
  [ -z "$tgt" ] && continue
  TARGET_COUNT=$((TARGET_COUNT + 1))
  for opt in -O0 -O2; do
    if "$PIRC" --target="$tgt" "$opt" -S "$TMP/portable.pir" -o "$TMP/out.s" 2>"$TMP/err.txt" && [ -s "$TMP/out.s" ]; then
      ok
    else
      fail "$tgt $opt -S (portable): $(head -n 3 "$TMP/err.txt")"
    fi
  done
  if "$PIRC" --target="$tgt" -O2 -S "$ROOT/tests/hir_exec/15_combined_hir_pipeline.pir" -o "$TMP/comb.s" 2>"$TMP/err.txt" && [ -s "$TMP/comb.s" ]; then
    ok
  else
    fail "$tgt -O2 -S (combined i128+simd): $(head -n 3 "$TMP/err.txt")"
  fi
done < <("$PIRC" --list-targets)
echo "  Checked $TARGET_COUNT canonical targets (-O0 and -O2 assembly)"

# 4. Cross-object assembly (-c) where LLVM clang / host assembler supports it
echo "[4/5] Verifying native & cross object emission (-c) across OS/object formats..."
OBJ_TARGETS=(
  "aarch64-apple-darwin"
  "x86_64-apple-darwin"
  "x86_64-unknown-linux-gnu"
  "x86_64-unknown-linux-musl"
  "x86_64-pc-windows-msvc"
  "x86_64-unknown-freebsd"
  "x86_64-unknown-openbsd"
  "x86_64-unknown-netbsd"
  "x86_64-unknown-dragonfly"
  "x86_64-unknown-elf"
  "aarch64-unknown-linux-gnu"
  "aarch64-unknown-linux-musl"
  "aarch64-pc-windows-msvc"
  "aarch64-unknown-freebsd"
  "aarch64-unknown-openbsd"
  "aarch64-unknown-netbsd"
  "aarch64-unknown-elf"
)
# Only run cross-target assembly when an upstream LLVM clang (supporting ELF/PE/Mach-O) is present
HAVE_LLVM_CLANG=0
if [ -x /opt/homebrew/opt/llvm/bin/clang ] || [ -x /usr/local/opt/llvm/bin/clang ]; then
  HAVE_LLVM_CLANG=1
elif [ "$(uname -s)" != "Darwin" ] && command -v clang >/dev/null 2>&1; then
  HAVE_LLVM_CLANG=1
fi

for tgt in "${OBJ_TARGETS[@]}"; do
  if [ "$HAVE_LLVM_CLANG" -eq 0 ]; then
    # On Linux without Homebrew LLVM, test native target only
    HOST_T=$("$PIRC" --print-target-info | awk -F= '$1=="triple"{print $2}')
    [ "$tgt" != "$HOST_T" ] && continue
  fi
  if "$PIRC" --target="$tgt" -O2 -c "$TMP/portable.pir" -o "$TMP/out.o" 2>"$TMP/err.txt" && [ -s "$TMP/out.o" ]; then
    ok
  else
    fail "$tgt -O2 -c: $(head -n 3 "$TMP/err.txt")"
  fi
done

# 5. Frontend cross-target smoke checks (for every built frontend present)
echo "[5/5] Verifying built frontends cross-compile via pirc --print-target-info..."
FE_CHECKED=0

if [ -x "$ROOT/frontends/cc-pir/cc-pir" ]; then
  FE_CHECKED=$((FE_CHECKED + 1))
  cat > "$TMP/fe.c" <<'EOF'
int add_mul(int a, int b) { return a * 3 + b; }
EOF
  for tgt in x86_64-unknown-linux-musl aarch64-unknown-netbsd x86_64-pc-windows-msvc riscv64-unknown-elf s390x-unknown-linux-gnu sparc64-unknown-openbsd m68k-unknown-netbsd avr-unknown-elf i8051-unknown-elf; do
    if PIRC="$PIRC" "$ROOT/frontends/cc-pir/cc-pir" --target="$tgt" -O2 -S "$TMP/fe.c" -o "$TMP/fe.s" 2>"$TMP/err.txt" && [ -s "$TMP/fe.s" ]; then
      ok
    else
      fail "cc-pir $tgt: $(head -n 3 "$TMP/err.txt")"
    fi
  done
fi

if [ -x "$ROOT/frontends/zig-pir/bin/zig-pir" ]; then
  FE_CHECKED=$((FE_CHECKED + 1))
  cat > "$TMP/fe.zig" <<'EOF'
export fn add_mul(a: i32, b: i32) i32 { return a * 3 + b; }
EOF
  for tgt in x86_64-unknown-linux-musl aarch64-unknown-netbsd x86_64-pc-windows-msvc riscv64-unknown-elf powerpc64le-unknown-linux-gnu s390x-unknown-linux-gnu sparc64-unknown-openbsd m68k-unknown-netbsd thumbv7em-none-eabihf avr-unknown-elf msp430-unknown-elf; do
    if PIRC="$PIRC" "$ROOT/frontends/zig-pir/bin/zig-pir" --target="$tgt" -O2 -S "$TMP/fe.zig" -o "$TMP/fe.s" 2>"$TMP/err.txt" && [ -s "$TMP/fe.s" ]; then
      ok
    else
      fail "zig-pir $tgt: $(head -n 3 "$TMP/err.txt")"
    fi
  done
fi

if [ -x "$ROOT/frontends/c3-pir/bin/c3-pir" ]; then
  FE_CHECKED=$((FE_CHECKED + 1))
  cat > "$TMP/fe.c3" <<'EOF'
module fe;
fn int add_mul(int a, int b) @export("add_mul") { return a * 3 + b; }
EOF
  for tgt in x86_64-unknown-linux-musl aarch64-unknown-netbsd x86_64-pc-windows-msvc riscv64-unknown-linux-gnu riscv32-unknown-elf x86_64-unknown-openbsd xtensa-unknown-elf powerpc64le-unknown-linux-gnu s390x-unknown-linux-gnu; do
    if PIRC="$PIRC" "$ROOT/frontends/c3-pir/bin/c3-pir" --no-stdlib --no-entry --target="$tgt" -O2 -S "$TMP/fe.c3" -o "$TMP/fe.s" 2>"$TMP/err.txt" && [ -s "$TMP/fe.s" ]; then
      ok
    else
      fail "c3-pir $tgt: $(head -n 3 "$TMP/err.txt")"
    fi
  done
fi

if [ -x "$ROOT/frontends/hare-pir/bin/hare-pir" ]; then
  FE_CHECKED=$((FE_CHECKED + 1))
  cat > "$TMP/fe.ha" <<'EOF'
export fn add_mul(a: i32, b: i32) i32 = { return a * 3 + b; };
EOF
  for tgt in x86_64-unknown-linux-musl aarch64-unknown-netbsd riscv64-unknown-linux-gnu powerpc64le-unknown-linux-gnu loongarch64-unknown-linux-gnu x86_64-unknown-freebsd x86_64-unknown-dragonfly aarch64-unknown-elf; do
    if PIRC="$PIRC" "$ROOT/frontends/hare-pir/bin/hare-pir" --no-main-wrapper --target="$tgt" -O2 -S "$TMP/fe.ha" -o "$TMP/fe.s" 2>"$TMP/err.txt" && [ -s "$TMP/fe.s" ]; then
      ok
    else
      fail "hare-pir $tgt: $(head -n 3 "$TMP/err.txt")"
    fi
  done
  # Hare requires 64-bit little-endian: verify clean rejection of 32-bit and big-endian
  for bad in riscv32-unknown-elf s390x-unknown-linux-gnu; do
    if PIRC="$PIRC" "$ROOT/frontends/hare-pir/bin/hare-pir" --no-main-wrapper --target="$bad" -S "$TMP/fe.ha" -o "$TMP/fe.s" >/dev/null 2>&1; then
      fail "hare-pir unexpectedly accepted unsupported arch '$bad'"
    else
      ok
    fi
  done
fi

if [ -x "$ROOT/frontends/blaise-pir/bin/blaise-pir" ]; then
  FE_CHECKED=$((FE_CHECKED + 1))
  cat > "$TMP/fe.pas" <<'EOF'
unit fe;
interface
function AddMul(a, b: Int32): Int32;
implementation
function AddMul(a, b: Int32): Int32;
begin
  Result := a * 3 + b;
end;
end.
EOF
  for tgt in x86_64-unknown-linux-musl aarch64-unknown-netbsd x86_64-pc-windows-msvc riscv64-unknown-linux-gnu powerpc64le-unknown-linux-gnu loongarch64-unknown-linux-gnu; do
    if PIRC="$PIRC" "$ROOT/frontends/blaise-pir/bin/blaise-pir" --target="$tgt" -O2 -S "$TMP/fe.pas" -o "$TMP/fe.s" 2>"$TMP/err.txt" && [ -s "$TMP/fe.s" ]; then
      ok
    else
      fail "blaise-pir $tgt: $(head -n 3 "$TMP/err.txt")"
    fi
  done
  # Blaise requires 64-bit little-endian: verify clean rejection of big-endian targets
  for bad in s390x-unknown-linux-gnu sparc64-unknown-openbsd; do
    if PIRC="$PIRC" "$ROOT/frontends/blaise-pir/bin/blaise-pir" --target="$bad" -S "$TMP/fe.pas" -o "$TMP/fe.s" >/dev/null 2>&1; then
      fail "blaise-pir unexpectedly accepted unsupported arch '$bad'"
    else
      ok
    fi
  done
fi
echo "  Verified $FE_CHECKED built frontends across cross-targets"

echo ""
echo "[target-matrix] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
