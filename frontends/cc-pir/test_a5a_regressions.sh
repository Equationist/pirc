#!/usr/bin/env bash
# Regression tests for cc-pir Track A5a fixes:
#  1. ty_int128 / ty_uint128 & _BitInt(>64) alignment on s390x (8), avr (1), msp430 (2), aarch64 (16)
#     and emit_opaque_agg_def preserving `, align 16` for _Alignas(16) structs on s390x
#  2. _Atomic __int128 runtime alignment guard (load, store, exchange, CAS)
#  3. IP16 over-alignment cap at 32768 (mask never wraps to 0x0)
#  4. Cross-target OS predefined macros (__APPLE__ vs __ELF__/__linux__ vs _WIN32)
#     and no host macOS SDK headers when cross-targeting Linux

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
SLIMCC="${SLIMCC:-$SCRIPT_DIR/cc-pir}"
PIRC="${PIRC:-$ROOT/build/pirc}"

TMPD="$(mktemp -d /tmp/slimcc_a5a_reg.XXXXXX)"
trap 'rm -rf "$TMPD"' EXIT

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }

check() {
  local name="$1"; shift
  if "$@"; then ok "$name"; else fail "$name"; fi
}

echo "=== Running cc-pir A5a Regression Suite ==="

# ---------------------------------------------------------------------------
# 1. __int128, _BitInt(>64) alignment & s390x opaque _Alignas(16) aggregate
# ---------------------------------------------------------------------------
cat > "$TMPD/t1_s390x.c" <<'EOF'
_Static_assert(_Alignof(__int128) == 8, "s390x __int128 align");
_Static_assert(_Alignof(unsigned __int128) == 8, "s390x unsigned __int128 align");
_Static_assert(_Alignof(_BitInt(128)) == 8, "s390x _BitInt(128) align");
struct Big16 {
  _Alignas(16) char pad[80];
};
struct Big16 passthrough(struct Big16 s) { return s; }
EOF
"$SLIMCC" --target=s390x-unknown-linux-gnu --emit-pir "$TMPD/t1_s390x.c" -o "$TMPD/t1_s390x.pir"
check "1a. s390x __int128/_BitInt(128) align & opaque _Alignas(16) verify" "$PIRC" --verify-hir "$TMPD/t1_s390x.pir"
check "1b. s390x opaque _Alignas(16) struct emits ', align 16'" grep -q ", align 16" "$TMPD/t1_s390x.pir"

cat > "$TMPD/t1_avr.c" <<'EOF'
_Static_assert(_Alignof(__int128) == 1, "avr __int128 align");
_Static_assert(_Alignof(unsigned __int128) == 1, "avr unsigned __int128 align");
_Static_assert(_Alignof(_BitInt(128)) == 1, "avr _BitInt(128) align");
int ok(void) { return 0; }
EOF
"$SLIMCC" --target=avr-unknown-elf --emit-pir "$TMPD/t1_avr.c" -o "$TMPD/t1_avr.pir"
check "1c. avr __int128/_BitInt(128) align 1 verify" "$PIRC" --verify-hir "$TMPD/t1_avr.pir"

cat > "$TMPD/t1_msp430.c" <<'EOF'
_Static_assert(_Alignof(__int128) == 2, "msp430 __int128 align");
_Static_assert(_Alignof(unsigned __int128) == 2, "msp430 unsigned __int128 align");
_Static_assert(_Alignof(_BitInt(128)) == 2, "msp430 _BitInt(128) align");
int ok(void) { return 0; }
EOF
"$SLIMCC" --target=msp430-unknown-elf --emit-pir "$TMPD/t1_msp430.c" -o "$TMPD/t1_msp430.pir"
check "1d. msp430 __int128/_BitInt(128) align 2 verify" "$PIRC" --verify-hir "$TMPD/t1_msp430.pir"

cat > "$TMPD/t1_a64.c" <<'EOF'
_Static_assert(_Alignof(__int128) == 16, "aarch64 __int128 align");
_Static_assert(_Alignof(_BitInt(128)) == 16, "aarch64 _BitInt(128) align");
int ok(void) { return 0; }
EOF
"$SLIMCC" --target=aarch64-apple-darwin --emit-pir "$TMPD/t1_a64.c" -o "$TMPD/t1_a64.pir"
check "1e. aarch64 __int128/_BitInt(128) align 16 verify" "$PIRC" --verify-hir "$TMPD/t1_a64.pir"

# ---------------------------------------------------------------------------
# 2. _Atomic __int128 misaligned runtime guard (load, store, exch, cas)
# ---------------------------------------------------------------------------
cat > "$TMPD/t2_atom128.c" <<'EOF'
#include <stdatomic.h>

__int128 load128(_Atomic __int128 *p) { return *p; }
void store128(_Atomic __int128 *p, __int128 v) { *p = v; }
__int128 exch128(_Atomic __int128 *p, __int128 v) { return atomic_exchange(p, v); }
int cas128(_Atomic __int128 *p, __int128 *exp, __int128 des) {
  return atomic_compare_exchange_strong(p, exp, des);
}

int main(void) {
  /* Deliberately 8-byte aligned buffer (not 16-byte aligned!) */
  unsigned char buf[32] __attribute__((aligned(16)));
  _Atomic __int128 *p = (_Atomic __int128 *)(buf + 8);
  store128(p, ((__int128)0x1234 << 64) | 0x5678);
  __int128 v = load128(p);
  if (v != (((__int128)0x1234 << 64) | 0x5678)) return 1;
  __int128 old = exch128(p, 99);
  if (old != v) return 2;
  __int128 exp = 99;
  if (!cas128(p, &exp, 123)) return 3;
  if (load128(p) != 123) return 4;
  return 0;
}
EOF
for tgt in s390x-unknown-linux-gnu aarch64-apple-darwin; do
  "$SLIMCC" --target="$tgt" --emit-pir "$TMPD/t2_atom128.c" -o "$TMPD/t2_${tgt}.pir"
  check "2a. $tgt _Atomic __int128 HIR verify" "$PIRC" --verify-hir "$TMPD/t2_${tgt}.pir"
  check "2b. $tgt _Atomic __int128 guards with & 15 + lock helpers" bash -c '
    grep -q "and\.i64 .*, 15" "'"$TMPD/t2_${tgt}.pir"'" &&
    grep -q "call @__pir_atomic_copy_n" "'"$TMPD/t2_${tgt}.pir"'" &&
    grep -q "call @__pir_atomic_exch_n" "'"$TMPD/t2_${tgt}.pir"'" &&
    grep -q "call @__pir_atomic_cas_n" "'"$TMPD/t2_${tgt}.pir"'"
  '
  check "2c. $tgt _Atomic __int128 misaligned interp exec" "$PIRC" --target="$tgt" --interp "$TMPD/t2_${tgt}.pir"
done

# ---------------------------------------------------------------------------
# 3. IP16 over-alignment cap (never wraps mask to 0x0; >= 65536 errors cleanly)
# ---------------------------------------------------------------------------
cat > "$TMPD/t3_ip16_err.c" <<'EOF'
int f(void) {
  _Alignas(65536) int x = 42;
  return x;
}
EOF
if "$SLIMCC" --target=msp430-unknown-elf --emit-pir "$TMPD/t3_ip16_err.c" -o "$TMPD/t3_ip16_err.pir" 2>"$TMPD/t3_err.log"; then
  fail "3a. msp430 _Alignas(65536) must error cleanly"
else
  check "3a. msp430 _Alignas(65536) errors cleanly" grep -q "exceeds 16-bit target" "$TMPD/t3_err.log"
fi

cat > "$TMPD/t3_ip16_align.c" <<'EOF'
int f(void) {
  _Alignas(16384) int x = 42;
  return x;
}
int g(int n) {
  _Alignas(32768) char vla[n];
  vla[0] = 7;
  return vla[0];
}
EOF
"$SLIMCC" --target=msp430-unknown-elf --emit-pir "$TMPD/t3_ip16_align.c" -o "$TMPD/t3_ip16.pir"
check "3b. msp430 over-aligned local(16384) & VLA(32768) HIR verify" "$PIRC" --verify-hir "$TMPD/t3_ip16.pir"
check "3c. msp430 over-alignment masks are 0xc000 and 0x8000 (never 0x0)" bash -c '
  grep -q "and\.i16 .*, 0xc000" "'"$TMPD/t3_ip16.pir"'" &&
  grep -q "and\.i16 .*, 0x8000" "'"$TMPD/t3_ip16.pir"'" &&
  ! grep -q "and\.i16 .*, 0x0$" "'"$TMPD/t3_ip16.pir"'"
'

# ---------------------------------------------------------------------------
# 4. Cross-target OS predefined macros & SDK isolation
# ---------------------------------------------------------------------------
cat > "$TMPD/t4_linux.c" <<'EOF'
#if !defined(__ELF__) || !defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#error "bad linux macros"
#endif
int ok(void) { return 1; }
EOF
"$SLIMCC" --target=x86_64-unknown-linux-gnu --emit-pir "$TMPD/t4_linux.c" -o "$TMPD/t4_linux.pir"
check "4a. Cross-target Linux defines __ELF__/__linux__ and not __APPLE__/_WIN32" "$PIRC" --verify-hir "$TMPD/t4_linux.pir"

cat > "$TMPD/t4_win.c" <<'EOF'
#if !defined(_WIN32) || !defined(_WIN64) || defined(__APPLE__) || defined(__linux__) || defined(__ELF__)
#error "bad windows macros"
#endif
int ok(void) { return 2; }
EOF
"$SLIMCC" --target=x86_64-pc-windows-msvc --emit-pir "$TMPD/t4_win.c" -o "$TMPD/t4_win.pir"
check "4b. Cross-target Windows defines _WIN32/_WIN64 and not __APPLE__/__linux__" "$PIRC" --verify-hir "$TMPD/t4_win.pir"

cat > "$TMPD/t4_mac.c" <<'EOF'
#if !defined(__APPLE__) || !defined(__MACH__) || defined(__linux__) || defined(__ELF__) || defined(_WIN32)
#error "bad macOS macros"
#endif
int ok(void) { return 3; }
EOF
"$SLIMCC" --target=aarch64-apple-darwin --emit-pir "$TMPD/t4_mac.c" -o "$TMPD/t4_mac.pir"
check "4c. Target macOS defines __APPLE__/__MACH__ and not __linux__/_WIN32" "$PIRC" --verify-hir "$TMPD/t4_mac.pir"

if [ "$(uname -s)" = "Darwin" ]; then
  cat > "$TMPD/t4_nomacsdk.c" <<'EOF'
#include <TargetConditionals.h>
int x;
EOF
  if "$SLIMCC" --target=x86_64-unknown-linux-gnu -E "$TMPD/t4_nomacsdk.c" >/dev/null 2>&1; then
    fail "4d. Cross-targeting Linux on macOS must not include macOS SDK headers"
  else
    ok "4d. Cross-targeting Linux on macOS does not include macOS SDK headers"
  fi
fi

# 5. Round-2 adversarial audit regressions (-fwrapv, returns_twice, GNU __atomic 3B struct,
#    static __int128 init, switch on unsigned __int128, __builtin_sub_overflow u128->s32).
cat > "$TMPD/t5_wrapv.c" <<'EOF'
int main(void) {
  volatile int x = 2147483647;
  return (x + 1) < 0 ? 0 : 1;
}
EOF
"$SLIMCC" -fwrapv --emit-pir "$TMPD/t5_wrapv.c" -o "$TMPD/t5_wrapv.pir"
check "5a. -fwrapv wraps signed overflow without [unsafe_s]" "$PIRC" --interp "$TMPD/t5_wrapv.pir"

cat > "$TMPD/t5_rt.c" <<'EOF'
extern int my_setjmp(void *) __attribute__((returns_twice));
int f(void *b) { int x = 1; if (my_setjmp(b) == 0) { x = 2; return 0; } return x; }
EOF
"$SLIMCC" --emit-pir "$TMPD/t5_rt.c" -o "$TMPD/t5_rt.pir"
check "5b. returns_twice emitted on extern decl" grep -q '\.proc extern @my_setjmp.*returns_twice' "$TMPD/t5_rt.pir"

cat > "$TMPD/t5_gnu_i128.c" <<'EOF'
#include <stdint.h>
struct S3 { char a[3]; };
struct Wrap3 { struct S3 s; char canary; };
static __int128 g_s128 = (__int128)0xffffffffffffffffull;
static unsigned __int128 g_u128 = (unsigned __int128)-1;
static int sw_u128(unsigned __int128 x) {
  switch (x) {
  case 0xffffffffffffffffull: return 1;
  default: return 0;
  }
}
int main(void) {
  struct Wrap3 w = {{{1, 2, 3}}, 0x55};
  struct S3 v = {{4, 5, 6}}, out = {{0, 0, 0}};
  __atomic_store(&w.s, &v, __ATOMIC_SEQ_CST);
  if (w.canary != 0x55) return 1;
  __atomic_load(&w.s, &out, __ATOMIC_SEQ_CST);
  if (out.a[0] != 4 || out.a[1] != 5 || out.a[2] != 6) return 2;
  if (g_s128 <= 0 || (uint64_t)(g_s128 >> 64) != 0ull) return 3;
  if ((uint64_t)(g_u128 >> 64) != 0xffffffffffffffffull) return 4;
  if (sw_u128(0xffffffffffffffffull) != 1 || sw_u128((unsigned __int128)-1) != 0) return 5;
  int32_t r = 0;
  if (__builtin_sub_overflow((unsigned __int128)3, (unsigned __int128)5, &r) != 0 || r != -2) return 6;
  if (__builtin_sub_overflow((unsigned __int128)0, (unsigned __int128)1 << 40, &r) != 1) return 7;
  return 0;
}
EOF
"$SLIMCC" --emit-pir "$TMPD/t5_gnu_i128.c" -o "$TMPD/t5_gnu_i128.pir"
check "5c. GNU __atomic S3 / static i128 / switch u128 / ckd_sub u128->s32 (--interp -O2)" "$PIRC" --interp -O2 "$TMPD/t5_gnu_i128.pir"

# ---------------------------------------------------------------------------
# 6. Frontend optimization macros, PIR flags, builtins, atomics, bitfields
# ---------------------------------------------------------------------------
O3_MACROS="$("$SLIMCC" -O3 -E -dM -x c /dev/null)"
O0_MACROS="$("$SLIMCC" -O0 -E -dM -x c /dev/null)"
OS_MACROS="$("$SLIMCC" -Os -E -dM -x c /dev/null)"
OF_MACROS="$("$SLIMCC" -Ofast -E -dM -x c /dev/null)"
check "6a. -O3 defines __OPTIMIZE__ without __NO_INLINE__ or __GNUC__" bash -c '
  grep -q "^#define __OPTIMIZE__ 1$" <<<"$1" &&
  ! grep -q "^#define __NO_INLINE__" <<<"$1" &&
  ! grep -q "^#define __GNUC__ " <<<"$1" &&
  grep -q "^#define __NO_INLINE__ 1$" <<<"$2" &&
  grep -q "^#define __OPTIMIZE_SIZE__ 1$" <<<"$3" &&
  grep -q "^#define __FAST_MATH__ 1$" <<<"$4"
' _ "$O3_MACROS" "$O0_MACROS" "$OS_MACROS" "$OF_MACROS"

cat > "$TMPD/t6_flags.c" << 'EOF'
#include <stdint.h>
struct Pair { int a, b, c; };
__attribute__((always_inline)) static int add1(int x) { return x + 1; }
__attribute__((noinline, pure)) int rd_only(const int *p) { return *p; }
int f2i(double d) { return (int)d; }
int my_clz(unsigned x) { return __builtin_clz(x); }
int ptr_idx(const struct Pair *p, int i) { return p[i].b; }
int hot_cold(int x) {
  if (__builtin_expect(x == 0, 0))
    return -1;
  return add1(x);
}
int copy_disjoint(void) { struct Pair a = {1, 2, 3}, b; b = a; return b.b; }
void copy_alias(struct Pair *dst, const struct Pair *src) { *dst = *src; }
double fmath(double a, double b) { return a * b + a; }
EOF
"$SLIMCC" -O3 --emit-pir "$TMPD/t6_flags.c" -o "$TMPD/t6_flags.pir"
"$SLIMCC" -Ofast --emit-pir "$TMPD/t6_flags.c" -o "$TMPD/t6_flags_fast.pir"
check "6b. PIR attributes, [unsafe]/[nonzero]/[inbounds]/[fast], memcpy/memmove verify" bash -c '
  "$1" --verify-hir "$2" &&
  "$1" --verify-hir "$3" &&
  grep -q "@rd_only.*, readonly, noinline" "$2" &&
  grep -q "fptosi.i32.*\[unsafe\]" "$2" &&
  grep -q "clz.i32.*\[nonzero\]" "$2" &&
  grep -q "ptr_add.i64.*\[inbounds\]" "$2" &&
  grep -q "    memcpy " "$2" &&
  grep -q "    memmove " "$2" &&
  grep -q "\[fast\]" "$3"
' _ "$PIRC" "$TMPD/t6_flags.pir" "$TMPD/t6_flags_fast.pir"

cat > "$TMPD/t6_builtins.c" << 'EOF'
#include <stdint.h>
#include <stdlib.h>
#include <math.h>
int main(void) {
  if (__builtin_bitreverse8(0x0du) != 0xb0u) return 1;
  if (__builtin_bitreverse32(0x12345678u) != 0x1e6a2c48u) return 2;
  if (__builtin_rotateleft32(0x12345678u, 8) != 0x34567812u) return 3;
  if (__builtin_rotateright64(0x0123456789abcdefULL, 16) != 0xcdef0123456789abULL) return 4;
  if (fabs(-3.5) != 3.5 || floor(2.9) != 2.0 || ceil(2.1) != 3.0) return 5;
  if (trunc(-2.9) != -2.0 || round(-2.5) != -3.0) return 6;
  if (fmin(4.0, 2.0) != 2.0 || fmax(4.0, 2.0) != 4.0) return 7;
  if (abs(-42) != 42 || labs(-100L) != 100L || llabs(-200LL) != 200LL) return 8;
  return 0;
}
EOF
"$SLIMCC" -O2 --emit-pir "$TMPD/t6_builtins.c" -o "$TMPD/t6_builtins.pir"
"$SLIMCC" -O2 -fno-builtin --emit-pir "$TMPD/t6_builtins.c" -o "$TMPD/t6_nobuiltin.pir"
check "6c. Native bit/math/abs builtins & stdlib lowering (--interp -O2) + -fno-builtin" bash -c '
  grep -q "bitrev.i32" "$2" && grep -q "rotl.i32" "$2" && grep -q "rotr.i64" "$2" &&
  grep -q "floor.f64" "$2" && grep -q "round.f64" "$2" && grep -q "fmin.f64" "$2" &&
  grep -q "call @floor" "$3" &&
  "$1" --interp -O2 "$2"
' _ "$PIRC" "$TMPD/t6_builtins.pir" "$TMPD/t6_nobuiltin.pir"

cat > "$TMPD/t6_atomics.c" << 'EOF'
#include <stdatomic.h>
static _Atomic int g = 10;
static int side = 0;
static memory_order get_mo(memory_order m) { side += 7; return m; }
int main(void) {
  int old = atomic_fetch_add_explicit(&g, 5, memory_order_relaxed);
  if (old != 10 || atomic_load_explicit(&g, memory_order_relaxed) != 15) return 1;
  atomic_store_explicit(&g, 20, memory_order_release);
  if (atomic_load_explicit(&g, memory_order_acquire) != 20) return 2;
  atomic_thread_fence(memory_order_relaxed);
  atomic_thread_fence(memory_order_acquire);
  int v = atomic_fetch_sub_explicit(&g, 3, get_mo(memory_order_acq_rel));
  if (v != 20 || atomic_load_explicit(&g, get_mo(memory_order_acquire)) != 17 || side != 14) return 3;
  return 0;
}
EOF
"$SLIMCC" -O2 --emit-pir "$TMPD/t6_atomics.c" -o "$TMPD/t6_atomics.pir"
check "6d. Native atomic_rmw/load/store memory_order & side-effect eval (--interp -O2)" bash -c '
  grep -q "atomic_rmw.add.i32.*\[relaxed\]" "$2" &&
  grep -q "atomic_load.i32.*\[relaxed\]" "$2" &&
  grep -q "atomic_store.i32.*\[release\]" "$2" &&
  grep -q "fence \[acquire\]" "$2" &&
  "$1" --interp -O2 "$2"
' _ "$PIRC" "$TMPD/t6_atomics.pir"

cat > "$TMPD/t6_bf.c" << 'EOF'
struct BF { unsigned a:5, b:11, c:16; };
struct ZeroBF { unsigned char a:5; unsigned char : 0; unsigned short b:11; };
struct Mixed { char x; unsigned a:5, b:11; char y; };
int main(void) {
  struct BF s = { 19, 1357, 43210 };
  if (s.a != 19 || s.b != 1357 || s.c != 43210) return 1;
  s.b = 987;
  if (s.a != 19 || s.b != 987 || s.c != 43210) return 2;
  struct ZeroBF z = { 13, 777 };
  z.b = 1234;
  if (z.a != 13 || z.b != 1234) return 3;
  struct Mixed m = { 7, 11, 555, 9 };
  m.b = 888;
  if (m.x != 7 || m.a != 11 || m.b != 888 || m.y != 9) return 4;
  return 0;
}
EOF
"$SLIMCC" -O2 --emit-pir "$TMPD/t6_bf.c" -o "$TMPD/t6_bf_le.pir"
"$SLIMCC" -O2 --target=s390x-unknown-linux-gnu --emit-pir "$TMPD/t6_bf.c" -o "$TMPD/t6_bf_be.pir"
check "6e. Aligned LE & BE (s390x) bitfields + zero-width/mixed safety (--interp -O2)" bash -c '
  grep -q "load.i16.*align 2" "$2" &&
  grep -q "store.i16.*align 2" "$2" &&
  "$1" --interp -O2 "$2" &&
  "$1" --target=s390x-unknown-linux-gnu --interp -O2 "$3"
' _ "$PIRC" "$TMPD/t6_bf_le.pir" "$TMPD/t6_bf_be.pir"

cat > "$TMPD/t6_builtins_ext.c" <<'EOF'
#if !defined(__has_feature) || !__has_feature(c_static_assert)
#error "expected __has_feature(c_static_assert)"
#endif
#if __has_feature(nonexistent_feature_xyz)
#error "unexpected unknown feature"
#endif
#if !__has_builtin(__builtin_fabsl) || !__has_builtin(__builtin_floorl) || \
    !__has_builtin(__builtin_ceill) || !__has_builtin(__builtin_truncl) || \
    !__has_builtin(__builtin_roundl) || !__has_builtin(__builtin_fminl) || \
    !__has_builtin(__builtin_fmaxl) || !__has_builtin(__builtin_fmal) || \
    !__has_builtin(__builtin_infl) || !__has_builtin(__builtin_huge_vall) || \
    !__has_builtin(__builtin_nanl) || !__has_builtin(__builtin_copysign) || \
    !__has_builtin(__builtin_assume) || !__has_builtin(__builtin_unpredictable) || \
    !__has_builtin(__builtin_complex)
#error "missing expected builtin in __has_builtin"
#endif

int main(void) {
  long double x = -3.75L;
  if (__builtin_fabsl(x) != 3.75L) return 1;
  if (__builtin_floorl(x) != -4.0L) return 2;
  if (__builtin_ceill(x) != -3.0L) return 3;
  if (__builtin_truncl(x) != -3.0L) return 4;
  if (__builtin_roundl(2.5L) != 3.0L) return 5;
  if (__builtin_fminl(2.0L, -5.0L) != -5.0L) return 6;
  if (__builtin_fmaxl(2.0L, -5.0L) != 2.0L) return 7;
  if (__builtin_fmal(2.0L, 3.0L, 4.0L) != 10.0L) return 8;
  if (!(__builtin_infl() > 1e100L)) return 9;
  if (!(__builtin_huge_vall() > 1e100L)) return 10;
  long double n = __builtin_nanl("");
  if (n == n) return 11;
  int side = 0;
  __builtin_assume(++side > 0);
  if (side != 0) return 12;
  if (__builtin_unpredictable(42) != 42L) return 13;
  if (__builtin_copysign(3.5, -1.0) != -3.5) return 14;
  if (__builtin_copysignf(-2.5f, 1.0f) != 2.5f) return 15;
  if (__builtin_copysignl(4.5L, -1.0L) != -4.5L) return 16;
  return 0;
}
EOF
"$SLIMCC" -O2 -fno-math-errno --emit-pir "$TMPD/t6_builtins_ext.c" -o "$TMPD/t6_builtins_ext.pir"
check "6f. __has_feature, long-double/copysign/assume/unpredictable builtins (--interp -O2)" \
  "$PIRC" --interp -O2 "$TMPD/t6_builtins_ext.pir"

echo "=== Summary: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
