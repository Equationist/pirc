#!/usr/bin/env bash
# Regression tests for cc-pir host-OS vs target-OS separation and target-agnosticism:
#  1. Native compile + run (-O0, -O2, -g debug info, --verify-hir)
#  2. -dumpmachine driven by pirc --print-target-info (order-independent with --target)
#  3. Cross-target -S & --emit-pir for Linux x86_64/riscv64, Windows x86_64,
#     FreeBSD/OpenBSD/NetBSD, and IP16 targets (z80, stm8, mos6502, avr)
#  4. Target-OS-driven linker/assembler flags (-static/-rdynamic/-pie/-no-pie,
#     no macOS -arch or xcrun SDK leaks when cross-targeting non-macOS)
#  5. Unreachable-pirc fallback (is_ip16_pir_target for z80/stm8/mos65*,
#     no hardcoded aarch64-apple-darwin fallback)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
CC_PIR="${CC_PIR:-$SCRIPT_DIR/cc-pir}"
PIRC="${PIRC:-$ROOT/build/pirc}"

TMPD="$(mktemp -d /tmp/cc_pir_host_target.XXXXXX)"
trap 'rm -rf "$TMPD"' EXIT

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }

check() {
  local name="$1"; shift
  if "$@"; then ok "$name"; else fail "$name"; fi
}

echo "=== Running cc-pir Host/Target-Agnostic Regression Suite ==="

# ---------------------------------------------------------------------------
# 1. Native compile + exec (-O0, -O2, -g, --verify-hir)
# ---------------------------------------------------------------------------
cat > "$TMPD/native.c" <<'EOF'
#include <stdio.h>
int add(int a, int b) { return a + b; }
int main(void) {
  int r = add(19, 23);
  printf("%d\n", r);
  return r == 42 ? 0 : 1;
}
EOF

"$CC_PIR" --pirc="$PIRC" -g --emit-pir "$TMPD/native.c" -o "$TMPD/native.pir"
check "1a. Native -g --emit-pir verifies HIR" "$PIRC" --verify-hir "$TMPD/native.pir"
check "1b. Native -g emits .dbg_cu with dir=" grep -q '\.dbg_cu !cu0, producer="cc-pir", lang="c", dir="' "$TMPD/native.pir"

"$CC_PIR" --pirc="$PIRC" -O0 "$TMPD/native.c" -o "$TMPD/native_O0"
check "1c. Native -O0 runs and prints 42" bash -c '[ "$("'"$TMPD/native_O0"'")" = "42" ]'

"$CC_PIR" --pirc="$PIRC" -O2 "$TMPD/native.c" -o "$TMPD/native_O2"
check "1d. Native -O2 runs and prints 42" bash -c '[ "$("'"$TMPD/native_O2"'")" = "42" ]'

# ---------------------------------------------------------------------------
# 2. -dumpmachine matches pirc --print-target-info (and works in either order)
# ---------------------------------------------------------------------------
HOST_TRIPLE="$("$PIRC" --print-target-info | awk -F= '$1=="triple"{print $2}')"
check "2a. Default -dumpmachine matches pirc host triple ($HOST_TRIPLE)" \
  bash -c '[ "$("'"$CC_PIR"'" --pirc="'"$PIRC"'" -dumpmachine)" = "'"$HOST_TRIPLE"'" ]'

for tgt in \
  x86_64-unknown-linux-gnu \
  riscv64-unknown-linux-gnu \
  x86_64-pc-windows-msvc \
  x86_64-unknown-freebsd \
  aarch64-unknown-openbsd \
  x86_64-unknown-netbsd \
  z80-unknown-elf \
  stm8-unknown-elf \
  mos6502-unknown-elf \
  avr-unknown-elf; do
  check "2b. -dumpmachine --target=$tgt" \
    bash -c '[ "$("'"$CC_PIR"'" --pirc="'"$PIRC"'" -dumpmachine --target="'"$tgt"'")" = "'"$tgt"'" ]'
done

# ---------------------------------------------------------------------------
# 3. Cross-target -S & --emit-pir + HIR verification + ABI/macro assertions
# ---------------------------------------------------------------------------
cat > "$TMPD/x_linux_x64.c" <<'EOF'
#if !defined(__linux__) || !defined(__ELF__) || !defined(__x86_64__) || defined(__APPLE__) || defined(_WIN32)
#error "bad x86_64-unknown-linux-gnu macros"
#endif
_Static_assert(sizeof(void *) == 8, "ptr64");
_Static_assert(sizeof(long) == 8, "lp64");
int f(int a, int b) { return a * 3 + b; }
EOF
"$CC_PIR" --pirc="$PIRC" --target=x86_64-unknown-linux-gnu --emit-pir "$TMPD/x_linux_x64.c" -o "$TMPD/x_linux_x64.pir"
check "3a. x86_64-unknown-linux-gnu HIR verify" "$PIRC" --verify-hir "$TMPD/x_linux_x64.pir"
check "3b. x86_64-unknown-linux-gnu -S" bash -c '"'"$CC_PIR"'" --pirc="'"$PIRC"'" --target=x86_64-unknown-linux-gnu -O2 -S "'"$TMPD/x_linux_x64.c"'" -o "'"$TMPD/x_linux_x64.s"'" && [ -s "'"$TMPD/x_linux_x64.s"'" ]'

cat > "$TMPD/x_rv64.c" <<'EOF'
#if !defined(__linux__) || !defined(__ELF__) || !defined(__riscv) || __riscv_xlen != 64 || defined(__APPLE__)
#error "bad riscv64-unknown-linux-gnu macros"
#endif
_Static_assert(sizeof(void *) == 8, "ptr64");
_Static_assert(sizeof(long) == 8, "lp64");
int f(int a, int b) { return a + b; }
EOF
"$CC_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu --emit-pir "$TMPD/x_rv64.c" -o "$TMPD/x_rv64.pir"
check "3c. riscv64-unknown-linux-gnu HIR verify" "$PIRC" --verify-hir "$TMPD/x_rv64.pir"
check "3d. riscv64-unknown-linux-gnu -S" bash -c '"'"$CC_PIR"'" --pirc="'"$PIRC"'" --target=riscv64-unknown-linux-gnu -O2 -S "'"$TMPD/x_rv64.c"'" -o "'"$TMPD/x_rv64.s"'" && [ -s "'"$TMPD/x_rv64.s"'" ]'

cat > "$TMPD/x_win64.c" <<'EOF'
#if !defined(_WIN32) || !defined(_WIN64) || !defined(__x86_64__) || defined(__APPLE__) || defined(__linux__) || defined(__ELF__)
#error "bad x86_64-pc-windows-msvc macros"
#endif
_Static_assert(sizeof(void *) == 8, "ptr64");
_Static_assert(sizeof(long) == 4, "llp64");
int f(int a, int b) { return a - b; }
EOF
"$CC_PIR" --pirc="$PIRC" --target=x86_64-pc-windows-msvc --emit-pir "$TMPD/x_win64.c" -o "$TMPD/x_win64.pir"
check "3e. x86_64-pc-windows-msvc HIR verify" "$PIRC" --verify-hir "$TMPD/x_win64.pir"
check "3f. x86_64-pc-windows-msvc -S" bash -c '"'"$CC_PIR"'" --pirc="'"$PIRC"'" --target=x86_64-pc-windows-msvc -O2 -S "'"$TMPD/x_win64.c"'" -o "'"$TMPD/x_win64.s"'" && [ -s "'"$TMPD/x_win64.s"'" ]'

for spec in \
  "x86_64-unknown-freebsd:__FreeBSD__" \
  "aarch64-unknown-openbsd:__OpenBSD__" \
  "x86_64-unknown-netbsd:__NetBSD__"; do
  tgt="${spec%%:*}"
  mac="${spec##*:}"
  cat > "$TMPD/x_${tgt}.c" <<EOF
#if !defined(${mac}) || !defined(__ELF__) || defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
#error "bad ${tgt} macros"
#endif
_Static_assert(sizeof(void *) == 8, "ptr64");
int f(int x) { return x + 1; }
EOF
  "$CC_PIR" --pirc="$PIRC" --target="$tgt" --emit-pir "$TMPD/x_${tgt}.c" -o "$TMPD/x_${tgt}.pir"
  check "3g. $tgt HIR verify" "$PIRC" --verify-hir "$TMPD/x_${tgt}.pir"
done

for spec in \
  "z80-unknown-elf:__Z80__" \
  "stm8-unknown-elf:__STM8__" \
  "mos6502-unknown-elf:__MOS6502__" \
  "avr-unknown-elf:__AVR__"; do
  tgt="${spec%%:*}"
  mac="${spec##*:}"
  cat > "$TMPD/x_${tgt}.c" <<EOF
#if !defined(${mac}) || !defined(__ELF__) || defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
#error "bad ${tgt} macros"
#endif
_Static_assert(sizeof(void *) == 2, "ip16 ptr");
_Static_assert(sizeof(int) == 2, "ip16 int");
int f(int a, int b) { return a + b; }
EOF
  "$CC_PIR" --pirc="$PIRC" --target="$tgt" --emit-pir "$TMPD/x_${tgt}.c" -o "$TMPD/x_${tgt}.pir"
  check "3h. $tgt HIR verify (IP16 ptr=2, int=2)" "$PIRC" --verify-hir "$TMPD/x_${tgt}.pir"
  check "3i. $tgt -S" bash -c '"'"$CC_PIR"'" --pirc="'"$PIRC"'" --target="'"$tgt"'" -O2 -S "'"$TMPD/x_${tgt}.c"'" -o "'"$TMPD/x_${tgt}.s"'" && [ -s "'"$TMPD/x_${tgt}.s"'" ]'
done

# ---------------------------------------------------------------------------
# 4. Target-OS-driven linker/assembler flags & no macOS -arch / SDK leak
# ---------------------------------------------------------------------------
cat > "$TMPD/empty.c" <<'EOF'
int main(void) { return 0; }
EOF
cat > "$TMPD/empty.s" <<'EOF'
.text
EOF

# Cross-target Linux: -static -rdynamic -pie -no-pie forwarded regardless of flag order, NO -arch or -isysroot!
"$CC_PIR" --pirc="$PIRC" -### -static -rdynamic -no-pie --target=x86_64-unknown-linux-gnu "$TMPD/empty.c" -o "$TMPD/a.out" >/dev/null 2>"$TMPD/ld_linux.log"
check "4a. Linux target forwards -static/-rdynamic/-no-pie to linker (before --target)" bash -c '
  grep -q "\"-static\"" "'"$TMPD/ld_linux.log"'" &&
  grep -q "\"-rdynamic\"" "'"$TMPD/ld_linux.log"'" &&
  grep -q "\"-no-pie\"" "'"$TMPD/ld_linux.log"'"
'
check "4b. Linux target linker has NO -arch or macOS SDK flags" bash -c '
  ! grep -q "\"-arch\"" "'"$TMPD/ld_linux.log"'" &&
  ! grep -q "MacOSX\.sdk" "'"$TMPD/ld_linux.log"'" &&
  ! grep -q "\"-isysroot\"" "'"$TMPD/ld_linux.log"'"
'

# Cross-target Linux .s assembly: NO -arch or -isysroot!
"$CC_PIR" --pirc="$PIRC" -### --target=x86_64-unknown-linux-gnu -c "$TMPD/empty.s" -o "$TMPD/empty.o" >/dev/null 2>"$TMPD/as_linux.log"
check "4c. Linux target host assembler has NO -arch or -isysroot" bash -c '
  ! grep -q "\"-arch\"" "'"$TMPD/as_linux.log"'" &&
  ! grep -q "\"-isysroot\"" "'"$TMPD/as_linux.log"'"
'

# Target macOS: -static/-rdynamic/-no-pie NOT forwarded to Darwin linker
"$CC_PIR" --pirc="$PIRC" -### -static -rdynamic -no-pie --target=aarch64-apple-darwin "$TMPD/empty.c" -o "$TMPD/a.out" >/dev/null 2>"$TMPD/ld_mac.log"
check "4d. macOS target drops ELF-only -static/-rdynamic/-no-pie" bash -c '
  ! grep -q "\"-static\"" "'"$TMPD/ld_mac.log"'" &&
  ! grep -q "\"-rdynamic\"" "'"$TMPD/ld_mac.log"'" &&
  ! grep -q "\"-no-pie\"" "'"$TMPD/ld_mac.log"'"
'
if [ "$(uname -s)" = "Darwin" ]; then
  check "4e. macOS target on Darwin host passes -arch arm64" grep -q '"-arch" "arm64"' "$TMPD/ld_mac.log"
fi

# -print-search-dirs when cross-targeting non-macOS must not leak MacOSX.sdk
for tgt in x86_64-unknown-linux-gnu x86_64-pc-windows-msvc z80-unknown-elf; do
  "$CC_PIR" --pirc="$PIRC" --target="$tgt" -print-search-dirs > "$TMPD/sdirs_${tgt}.txt"
  check "4f. -print-search-dirs for $tgt does not leak MacOSX.sdk" bash -c '
    ! grep -q "MacOSX\.sdk" "'"$TMPD/sdirs_${tgt}.txt"'" &&
    ! grep -q "/Applications/Xcode" "'"$TMPD/sdirs_${tgt}.txt"'"
  '
done

# ---------------------------------------------------------------------------
# 5. Unreachable-pirc fallback: IP16 targets & no hardcoded aarch64-apple-darwin
# ---------------------------------------------------------------------------
for tgt in z80-unknown-elf stm8-unknown-elf mos6502-unknown-elf mos65816-unknown-elf; do
  cat > "$TMPD/fb_${tgt}.c" <<'EOF'
_Static_assert(sizeof(void *) == 2, "fallback ip16 ptr");
_Static_assert(sizeof(int) == 2, "fallback ip16 int");
int f(int x) { return x + 1; }
EOF
  "$CC_PIR" --pirc=/nonexistent/pirc --target="$tgt" --emit-pir "$TMPD/fb_${tgt}.c" -o "$TMPD/fb_${tgt}.pir"
  check "5a. Unreachable-pirc fallback $tgt uses IP16 (ptr=2, int=2)" \
    grep -q "^\\.target \"$tgt\"" "$TMPD/fb_${tgt}.pir"
done

check "5b. Unreachable-pirc fallback -dumpmachine honors --target" \
  bash -c '[ "$("'"$CC_PIR"'" --pirc=/nonexistent/pirc --target=x86_64-unknown-linux-gnu -dumpmachine)" = "x86_64-unknown-linux-gnu" ]'

echo ""
echo "=== cc-pir Host/Target-Agnostic Summary: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
