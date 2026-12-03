#!/usr/bin/env bash
# Regression tests for slimcc-pir Track A1 fixes:
#  1. va_list indirection (Win64 x64, s390x, powerpc32, x86_64 SysV, aarch64 Linux)
#  2. Big-endian static initializers, wide strings, constexpr, and bitfields (aligned & 9-byte packed)
#  3. 32-bit int/unsigned int signext/zeroext on ppc64le, s390x, sparc64 (and preserved on rv64/mips64)
#  4. 2-byte wchar_t wide string literals (L"..." + concat) on Windows LLP64 and IP16
#  5. IP16 bitfield compound assignment promotion/signing in gen_expr_with_null_lhs
#  6. IP16 __builtin_bswap32 32-bit operand/result width (runtime + constant folding)
#  7. Target-model-aware stddef.h and stdatomic.h typedefs (LP64, LLP64, ILP32, IP16)
#  8. Packed & IP16 complex load/pack alignment (no hardcoded align 4/8)
#  9. __int128 bitfields (<=64 bits) and __int128 checked arithmetic (ckd_add/sub/mul)
# 10. Default plain char signedness on unsigned-char ABIs + pir_tinfo Darwin/Mach-O checks

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
SLIMCC="${SLIMCC:-$SCRIPT_DIR/slimcc-pir}"
PIRC="${PIRC:-$ROOT/build/pirc}"

TMPD="$(mktemp -d /tmp/slimcc_a1_reg.XXXXXX)"
trap 'rm -rf "$TMPD"' EXIT

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }

check() {
  local name="$1"; shift
  if "$@"; then ok "$name"; else fail "$name"; fi
}

echo "=== Running slimcc-pir A1 Regression Suite ==="

# ---------------------------------------------------------------------------
# 1. va_list indirection (Win64 x64, s390x, powerpc32, x86_64 SysV)
# ---------------------------------------------------------------------------
cat > "$TMPD/t1_win64.c" <<'EOF'
#include <stdarg.h>
int f(int n, ...) {
  va_list ap, ap2;
  va_start(ap, n);
  va_copy(ap2, ap);
  int v = va_arg(ap2, int);
  va_end(ap2);
  va_end(ap);
  return v;
}
EOF
"$SLIMCC" --target=x86_64-pc-windows-msvc --emit-pir "$TMPD/t1_win64.c" -o "$TMPD/t1_win64.pir"
check "1a. Win64 va_list HIR verify" "$PIRC" --verify-hir "$TMPD/t1_win64.pir"
check "1b. Win64 local va_start passes slot addr (not load.ptr)" bash -c '
  awk "/va_start/{print prev} {prev=\$0}" "'"$TMPD/t1_win64.pir"'" | grep -q "ptr_add\.i64 %loc_"
'

cat > "$TMPD/t1_param.c" <<'EOF'
#include <stdarg.h>
int g(va_list ap) {
  va_list cp;
  va_copy(cp, ap);
  int v = va_arg(cp, int);
  va_end(cp);
  return v;
}
EOF
for tgt in s390x-unknown-linux-gnu powerpc-unknown-linux-gnu x86_64-unknown-linux-gnu; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t1_param.c" -o "$TMPD/t1_${tgt}.pir"
  check "1c. $tgt va_list param HIR verify" "$PIRC" --verify-hir "$TMPD/t1_${tgt}.pir"
  check "1d. $tgt va_list param loads decayed ptr" bash -c '
    grep -q "load\.ptr %loc_0" "'"$TMPD/t1_${tgt}.pir"'"
  '
done

# ---------------------------------------------------------------------------
# 2. Big-endian multi-byte static init, wide strings, constexpr, and bitfields
# ---------------------------------------------------------------------------
cat > "$TMPD/t2_be.c" <<'EOF'
int g_i32 = 0x12345678;
double g_f64 = 1.0;
_Complex float g_cf = 1.0f + 2.0fi;
#if __SIZEOF_POINTER__ == 8
__int128 g_i128 = -1;
#endif
const __UINT16_TYPE__ *g_u16 = u"AB";
const __UINT32_TYPE__ *g_u32 = U"AB";

struct BF { unsigned int a : 4; unsigned int b : 12; unsigned int c : 16; };
struct BF g_bf = { 0x1, 0x234, 0x5678 };

struct __attribute__((packed)) PBF {
  unsigned char p : 3;
  unsigned long long q : 62;
  unsigned char r : 7;
};
struct PBF g_pbf = { 5, 0x123456789abcdefULL, 0x5a };

int main(void) {
  unsigned char *p;
  p = (unsigned char *)&g_i32;
  if (p[0] != 0x12 || p[1] != 0x34 || p[2] != 0x56 || p[3] != 0x78) return 1;
  p = (unsigned char *)&g_f64;
  if (p[0] != 0x3f || p[1] != 0xf0 || p[2] != 0 || p[7] != 0) return 2;
  if (g_u16[0] != 'A' || g_u16[1] != 'B' || g_u16[2] != 0) return 3;
  if (g_u32[0] != 'A' || g_u32[1] != 'B' || g_u32[2] != 0) return 4;
  if (g_bf.a != 0x1 || g_bf.b != 0x234 || g_bf.c != 0x5678) return 5;
  p = (unsigned char *)&g_bf;
  if (p[0] != 0x12 || p[1] != 0x34 || p[2] != 0x56 || p[3] != 0x78) return 6;
  g_bf.b = 0xabc;
  if (g_bf.a != 0x1 || g_bf.b != 0xabc || g_bf.c != 0x5678) return 7;
  if (p[0] != 0x1a || p[1] != 0xbc || p[2] != 0x56 || p[3] != 0x78) return 8;
  if (g_pbf.p != 5 || g_pbf.q != 0x123456789abcdefULL || g_pbf.r != 0x5a) return 9;
  g_pbf.q = 0x3fedcba987654321ULL;
  if (g_pbf.p != 5 || g_pbf.q != 0x3fedcba987654321ULL || g_pbf.r != 0x5a) return 10;
  if (__real__ g_cf != 1.0f || __imag__ g_cf != 2.0f) return 11;
#if __SIZEOF_POINTER__ == 8
  if (g_i128 != -1) return 12;
#endif
  return 0;
}
EOF
for tgt in s390x-unknown-linux-gnu powerpc-unknown-linux-gnu sparc64-unknown-linux-gnu mips64-unknown-linux-gnu; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t2_be.c" -o "$TMPD/t2_${tgt}.pir"
  check "2a. $tgt BE HIR verify" "$PIRC" --verify-hir "$TMPD/t2_${tgt}.pir"
  check "2b. $tgt BE static init + bitfield interp exec" "$PIRC" --target="$tgt" --interp "$TMPD/t2_${tgt}.pir"
done

# ---------------------------------------------------------------------------
# 3. 32-bit signext/zeroext on ppc64le, s390x, sparc64 (and NOT on rv64/mips64)
# ---------------------------------------------------------------------------
cat > "$TMPD/t3_ext.c" <<'EOF'
extern int ext(int a, unsigned int b);
unsigned int caller(int x, unsigned int y) { return (unsigned int)ext(x, y); }
EOF
for tgt in powerpc64le-unknown-linux-gnu s390x-unknown-linux-gnu sparc64-unknown-linux-gnu; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t3_ext.c" -o "$TMPD/t3_${tgt}.pir"
  check "3a. $tgt HIR verify" "$PIRC" --verify-hir "$TMPD/t3_${tgt}.pir"
  check "3b. $tgt emits i32 signext/zeroext on decl & def" bash -c '
    grep -q "extern func @ext(i32 signext, i32 zeroext) -> i32 cc \"c\" signext" "'"$TMPD/t3_${tgt}.pir"'" &&
    grep -q "export func @caller(%p_0: i32 signext, %p_1: i32 zeroext) -> i32 cc \"c\" zeroext" "'"$TMPD/t3_${tgt}.pir"'"
  '
done
for tgt in riscv64-unknown-linux-gnu mips64-unknown-linux-gnu; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t3_ext.c" -o "$TMPD/t3_${tgt}.pir"
  check "3c. $tgt omits i32 zeroext (ABI mandates sext32)" bash -c '
    grep -q "extern func @ext(i32, i32) -> i32 cc \"c\"$" "'"$TMPD/t3_${tgt}.pir"'"
  '
done

# ---------------------------------------------------------------------------
# 4. 2-byte wchar_t wide string literals (Windows LLP64 & IP16)
# ---------------------------------------------------------------------------
cat > "$TMPD/t4_wstr.c" <<'EOF'
#include <stddef.h>
_Static_assert(sizeof(L"ABC") == 8, "2-byte wchar_t L\"ABC\" size");
_Static_assert(sizeof(L"AB" "C") == 8, "2-byte wchar_t concat size");
const wchar_t *s1 = L"ABC";
const wchar_t *s2 = L"AB" "C";
int main(void) {
  if (s1[0] != 'A' || s1[1] != 'B' || s1[2] != 'C' || s1[3] != 0) return 1;
  if (s2[0] != 'A' || s2[1] != 'B' || s2[2] != 'C' || s2[3] != 0) return 2;
  return 0;
}
EOF
for tgt in x86_64-pc-windows-msvc avr-unknown-elf msp430-unknown-elf; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t4_wstr.c" -o "$TMPD/t4_${tgt}.pir"
  check "4a. $tgt 2-byte wchar_t L-string verify" "$PIRC" --verify-hir "$TMPD/t4_${tgt}.pir"
  check "4b. $tgt 2-byte wchar_t L-string interp exec" "$PIRC" --target="$tgt" --interp "$TMPD/t4_${tgt}.pir"
done

# ---------------------------------------------------------------------------
# 5 & 6. IP16 bitfield promotion/signing & __builtin_bswap32
# ---------------------------------------------------------------------------
cat > "$TMPD/t56_ip16.c" <<'EOF'
struct S {
  unsigned long x : 20;
  unsigned int y : 16;
};
_Static_assert(__builtin_bswap32(0x12345678UL) == 0x78563412UL, "const bswap32");
_Static_assert(__builtin_bswap16(0x1234U) == 0x3412U, "const bswap16");

unsigned long test_ip16(struct S *s) {
  s->x += 1;
  s->y >>= 1;
  return __builtin_bswap32(s->x);
}
int main(void) {
  struct S s = { 0x10000UL, 0x8000U };
  unsigned long r = test_ip16(&s);
  if (s.x != 0x10001UL) return 1;
  if (s.y != 0x4000U) return 2;
  if (r != 0x01000100UL) return 3;
  return 0;
}
EOF
for tgt in avr-unknown-elf msp430-unknown-elf; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t56_ip16.c" -o "$TMPD/t56_${tgt}.pir"
  check "5/6a. $tgt IP16 bitfield & bswap32 verify" "$PIRC" --verify-hir "$TMPD/t56_${tgt}.pir"
  check "5/6b. $tgt IP16 emits bswap.i32" grep -q "bswap\.i32" "$TMPD/t56_${tgt}.pir"
  check "5/6c. $tgt IP16 bitfield & bswap32 interp exec" "$PIRC" --target="$tgt" --interp "$TMPD/t56_${tgt}.pir"
done

# ---------------------------------------------------------------------------
# 7. stddef.h & stdatomic.h target-model-aware typedefs
# ---------------------------------------------------------------------------
cat > "$TMPD/t7_hdrs.c" <<'EOF'
#include <stddef.h>
#include <stdatomic.h>
_Static_assert(sizeof(size_t) == sizeof(sizeof(0)), "size_t");
_Static_assert(sizeof(ptrdiff_t) == sizeof(void *), "ptrdiff_t");
_Static_assert(sizeof(wchar_t) == __SIZEOF_WCHAR_T__, "wchar_t");
_Static_assert(sizeof(atomic_size_t) == sizeof(size_t), "atomic_size_t");
_Static_assert(sizeof(atomic_ptrdiff_t) == sizeof(ptrdiff_t), "atomic_ptrdiff_t");
_Static_assert(sizeof(atomic_intptr_t) == sizeof(void *), "atomic_intptr_t");
_Static_assert(sizeof(atomic_uintptr_t) == sizeof(void *), "atomic_uintptr_t");
_Static_assert(sizeof(atomic_int_least16_t) == 2, "atomic_i16");
_Static_assert(sizeof(atomic_int_least32_t) == 4, "atomic_i32");
_Static_assert(sizeof(atomic_int_least64_t) == 8, "atomic_i64");
_Static_assert(sizeof(atomic_char16_t) == 2, "atomic_char16_t");
_Static_assert(sizeof(atomic_char32_t) == 4, "atomic_char32_t");
_Static_assert(sizeof(atomic_wchar_t) == sizeof(wchar_t), "atomic_wchar_t");
_Static_assert(sizeof(atomic_intmax_t) == 8, "atomic_intmax_t");
int ok(void) { return 0; }
EOF
for tgt in aarch64-apple-darwin x86_64-pc-windows-msvc armv7-unknown-linux-gnueabihf avr-unknown-elf; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t7_hdrs.c" -o "$TMPD/t7_${tgt}.pir"
  check "7. $tgt stddef.h/stdatomic.h typedefs" "$PIRC" --verify-hir "$TMPD/t7_${tgt}.pir"
done

# ---------------------------------------------------------------------------
# 8. emit_complex_load / emit_complex_pack packed & IP16 alignment
# ---------------------------------------------------------------------------
cat > "$TMPD/t8_cplx.c" <<'EOF'
struct __attribute__((packed)) P { char c; _Complex double z; };
double f_add(struct P *p) { return __real__(p->z + 1.0); }
double f_cast(struct P *p) { return (double)p->z; }
int f_bool(struct P *p) { return !p->z; }
EOF
"$SLIMCC" --target=sparc64-unknown-linux-gnu --emit-pir "$TMPD/t8_cplx.c" -o "$TMPD/t8_sparc64.pir"
check "8a. SPARC64 packed complex verify" "$PIRC" --verify-hir "$TMPD/t8_sparc64.pir"
check "8b. SPARC64 packed complex uses align 1 on packed loads" bash -c '
  grep -q "load\.f64 .*, align 1" "'"$TMPD/t8_sparc64.pir"'" &&
  ! awk "/func @f_cast/,/^}/" "'"$TMPD/t8_sparc64.pir"'" | grep -q "load\.f64.*align 8" &&
  ! awk "/func @f_bool/,/^}/" "'"$TMPD/t8_sparc64.pir"'" | grep -q "load\.f64.*align 8"
'

cat > "$TMPD/t8_avr.c" <<'EOF'
_Complex double add_cd(_Complex double a, _Complex double b) { return a + b; }
EOF
"$SLIMCC" --target=avr-unknown-elf --emit-pir "$TMPD/t8_avr.c" -o "$TMPD/t8_avr.pir"
check "8c. AVR complex pack verify" "$PIRC" --verify-hir "$TMPD/t8_avr.pir"
check "8d. AVR complex pack uses align 1 (no align 8)" bash -c '
  ! grep -q "align 8" "'"$TMPD/t8_avr.pir"'"
'

# ---------------------------------------------------------------------------
# 9. __int128 bitfields (<=64 bits) and __int128 ckd_add/sub/mul
# ---------------------------------------------------------------------------
cat > "$TMPD/t9_i128.c" <<'EOF'
#include <stdbool.h>
#include <stdckdint.h>

struct S {
  unsigned __int128 u : 40;
  __int128 s : 40;
};

int main(void) {
  struct S bf = {0, 0};
  bf.u = ((unsigned __int128)1 << 40) - 1;
  bf.s = -12345;
  if (bf.u != (((unsigned __int128)1 << 40) - 1)) return 1;
  if (bf.s != -12345) return 2;

  __int128 max_s = ( __int128)(((unsigned __int128)1 << 127) - 1);
  __int128 rs = 0;
  if (ckd_add(&rs, (__int128)10, (__int128)20) || rs != 30) return 3;
  if (!ckd_add(&rs, max_s, (__int128)1)) return 4;

  unsigned __int128 max_u = ~(unsigned __int128)0;
  unsigned __int128 ru = 0;
  if (ckd_add(&ru, (unsigned __int128)5, (unsigned __int128)7) || ru != 12) return 5;
  if (!ckd_add(&ru, max_u, (unsigned __int128)1)) return 6;
  if (!ckd_sub(&ru, (unsigned __int128)0, (unsigned __int128)1)) return 7;
  if (ckd_mul(&ru, (unsigned __int128)1000000, (unsigned __int128)2000000) || ru != 2000000000000ULL) return 8;
  if (!ckd_mul(&ru, (unsigned __int128)1 << 80, (unsigned __int128)1 << 80)) return 9;

  int ri = 0;
  if (ckd_add(&ri, (__int128)100, (__int128)200) || ri != 300) return 10;
  if (!ckd_add(&ri, (__int128)0x7fffffff, (__int128)1)) return 11;
  return 0;
}
EOF
"$SLIMCC" --target=aarch64-apple-darwin --emit-pir "$TMPD/t9_i128.c" -o "$TMPD/t9_i128.pir"
check "9a. __int128 bitfield & ckd_* HIR verify" "$PIRC" --verify-hir "$TMPD/t9_i128.pir"
check "9b. __int128 bitfield & ckd_* interp exec" "$PIRC" --target=aarch64-apple-darwin --interp "$TMPD/t9_i128.pir"
if [ "$(uname -s)" = "Darwin" ] && [ "$(uname -m)" = "arm64" ]; then
  "$SLIMCC" -O2 "$TMPD/t9_i128.c" -o "$TMPD/t9_i128_bin"
  check "9c. __int128 bitfield & ckd_* native ARM64 exec" "$TMPD/t9_i128_bin"
fi

# ---------------------------------------------------------------------------
# 10. Default plain char signedness + pir_tinfo Darwin/Mach-O checks
# ---------------------------------------------------------------------------
cat > "$TMPD/t10_uchar.c" <<'EOF'
_Static_assert((char)-1 > 0, "unsigned char");
int f(char c) { return c; }
EOF
for tgt in aarch64-unknown-linux-gnu armv7-unknown-linux-gnueabihf riscv64-unknown-linux-gnu powerpc64le-unknown-linux-gnu s390x-unknown-linux-gnu; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t10_uchar.c" -o "$TMPD/t10_${tgt}.pir"
  check "10a. $tgt unsigned plain char + zeroext" grep -q "func @f(%p_0: i8 zeroext)" "$TMPD/t10_${tgt}.pir"
done

cat > "$TMPD/t10_schar.c" <<'EOF'
_Static_assert((char)-1 < 0, "signed char");
int f(char c) { return c; }
EOF
for tgt in aarch64-apple-darwin arm64-apple-macos x86_64-unknown-linux-gnu x86_64-pc-windows-msvc sparc64-unknown-linux-gnu; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t10_schar.c" -o "$TMPD/t10s_${tgt}.pir"
  check "10b. $tgt signed plain char + signext" grep -q "func @f(%p_0: i8 signext)" "$TMPD/t10s_${tgt}.pir"
done
"$SLIMCC" --target=aarch64-unknown-linux-gnu -fsigned-char --emit-pir "$TMPD/t10_schar.c" -o "$TMPD/t10_override.pir"
check "10c. -fsigned-char overrides target default" grep -q "func @f(%p_0: i8 signext)" "$TMPD/t10_override.pir"

cat > "$TMPD/t10_macos.c" <<'EOF'
extern int foo(void) __asm("_bar");
int call_foo(void) { return foo(); }
_BitInt(24) bi_id(_BitInt(24) x) { return x; }
EOF
"$SLIMCC" --target=arm64-apple-macos --emit-pir "$TMPD/t10_macos.c" -o "$TMPD/t10_macos.pir"
check "10d. arm64-apple-macos __asm strips 1 leading _ & BitInt(24)->i32" bash -c '
  grep -q "extern func @bar()" "'"$TMPD/t10_macos.pir"'" &&
  grep -q "export func @bi_id(%p_0: i32) -> i32" "'"$TMPD/t10_macos.pir"'"
'

echo "=== Summary: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
