#!/usr/bin/env bash
# Real-world usability regression tests for slimcc-pir:
#   - macOS SDK header fixes (TargetConditionals.h, _OSByteOrder.h, sys/cdefs.h)
#   - GNU extern inline (__gnu_inline__) linkage
#   - Driver compatibility (-Wl,..., -Xlinker, -arch, -dynamiclib/-shared,
#     -install_name, -flat_namespace/-undefined, -flto*, .s/.S assembly files)
#   - C-level -O2 loop-rotation SSA dominance regression
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SLIMCC="${SLIMCC:-$ROOT/frontends/slimcc-pir/slimcc-pir}"
PIRC="${PIRC:-$ROOT/build/pirc}"
export PIRC

TMP="$(mktemp -d "${TMPDIR:-/tmp}/slimcc_realworld.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }

run_compile_exec() {
    local name="$1"; shift
    local bin="$TMP/$name.bin"
    if "$SLIMCC" "$@" -o "$bin" 2>"$TMP/$name.err"; then
        if "$bin" 2>>"$TMP/$name.err"; then
            ok "$name"
        else
            fail "$name (runtime exit $?): $(head -n 3 "$TMP/$name.err")"
        fi
    else
        fail "$name (compile/link): $(head -n 5 "$TMP/$name.err")"
    fi
}

echo "[slimcc-realworld] Testing macOS SDK headers (default + strict ISO modes)..."

cat << 'EOF' > "$TMP/sdk_headers.c"
#include <TargetConditionals.h>
#include <arpa/inet.h>
#include <libkern/OSByteOrder.h>
#include <signal.h>
#include <sys/select.h>
#include <os/lock.h>
#include <mach/mach_time.h>

#ifdef __GNUC__
#error "__GNUC__ leaked out of macOS platform_fix headers!"
#endif

static volatile uint16_t v16 = 0x1234;
static volatile uint32_t v32 = 0x12345678u;

int main(void) {
#if !TARGET_OS_OSX
    return 1;
#endif
#if defined(__arm64__) && !TARGET_CPU_ARM64
    return 2;
#endif
#if defined(__x86_64__) && !TARGET_CPU_X86_64
    return 3;
#endif
    if (ntohs(htons(0x1234)) != 0x1234) return 4;
    if (ntohs(htons(v16)) != 0x1234) return 5;
    if (ntohl(htonl(0x12345678u)) != 0x12345678u) return 6;
    if (ntohl(htonl(v32)) != 0x12345678u) return 7;
    if (htons(0x1234) != 0x3412) return 8;

    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGINT);
    if (!sigismember(&ss, SIGINT)) return 9;
    sigdelset(&ss, SIGINT);
    if (sigismember(&ss, SIGINT)) return 10;

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(3, &fds);
    if (!FD_ISSET(3, &fds)) return 11;
    FD_CLR(3, &fds);
    if (FD_ISSET(3, &fds)) return 12;

    os_unfair_lock lk = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&lk);
    os_unfair_lock_unlock(&lk);

    if (mach_absolute_time() == 0) return 13;
    return 0;
}
EOF

run_compile_exec "sdk_headers_default" -O2 "$TMP/sdk_headers.c"
run_compile_exec "sdk_headers_c99"     -O2 -std=c99 "$TMP/sdk_headers.c"
run_compile_exec "sdk_headers_c17"     -O2 -std=c17 "$TMP/sdk_headers.c"
run_compile_exec "sdk_headers_x86_64"  -O2 -arch x86_64 "$TMP/sdk_headers.c"

echo "[slimcc-realworld] Testing extern inline __attribute__((__gnu_inline__))..."

cat << 'EOF' > "$TMP/gnu_inline.h"
extern __inline __attribute__((__gnu_inline__)) int gi_add1(int x) {
    return x + 1;
}
EOF
cat << 'EOF' > "$TMP/gnu_inline_a.c"
#include "gnu_inline.h"
int call_from_a(int x) { return gi_add1(x); }
EOF
cat << 'EOF' > "$TMP/gnu_inline_b.c"
#include "gnu_inline.h"
int call_from_a(int x);
int main(void) {
    return (gi_add1(20) == 21 && call_from_a(41) == 42) ? 0 : 1;
}
EOF
run_compile_exec "gnu_inline_multi_tu" -O2 -I"$TMP" "$TMP/gnu_inline_a.c" "$TMP/gnu_inline_b.c"

cat << 'EOF' > "$TMP/gnu_inline_override.c"
#include "gnu_inline.h"
int gi_add1(int x) { return x + 10; }
int main(void) { return gi_add1(32) == 42 ? 0 : 1; }
EOF
run_compile_exec "gnu_inline_override" -O2 -I"$TMP" "$TMP/gnu_inline_override.c"

echo "[slimcc-realworld] Testing driver flags (-Wl,, -Xlinker, -arch, -dynamiclib, -shared, -flto, .s/.S)..."

cat << 'EOF' > "$TMP/simple.c"
int main(void) { return 0; }
EOF

run_compile_exec "driver_wl_flags" \
    -O2 -Wl,-search_paths_first -Wl,-dead_strip -Wl,-rpath,/tmp \
    -Xlinker -headerpad_max_install_names \
    -mmacosx-version-min=14.0 -flto=auto -ffat-lto-objects \
    -fdiagnostics-color=always -fstack-protector-strong \
    -fno-semantic-interposition -flat_namespace -undefined warning \
    "$TMP/simple.c"

run_compile_exec "driver_opt_levels_Og"    -Og    "$TMP/simple.c"
run_compile_exec "driver_opt_levels_Ofast" -Ofast "$TMP/simple.c"

# Shared library (-dynamiclib + -install_name + -compatibility_version + -current_version)
cat << 'EOF' > "$TMP/mylib.c"
int mylib_mul(int a, int b) { return a * b; }
EOF
cat << 'EOF' > "$TMP/mylib_use.c"
int mylib_mul(int a, int b);
int main(void) { return mylib_mul(6, 7) == 42 ? 0 : 1; }
EOF
if "$SLIMCC" -O2 -fPIC -c "$TMP/mylib.c" -o "$TMP/mylib.o" 2>"$TMP/dylib.err" && \
   "$SLIMCC" -dynamiclib -install_name "@rpath/libmylib.1.dylib" \
       -compatibility_version 1.0 -current_version 1.0.0 \
       "$TMP/mylib.o" -o "$TMP/libmylib.1.dylib" 2>>"$TMP/dylib.err" && \
   "$SLIMCC" -O2 "$TMP/mylib_use.c" "$TMP/libmylib.1.dylib" \
       -Wl,-rpath,"$TMP" -o "$TMP/mylib_use" 2>>"$TMP/dylib.err" && \
   "$TMP/mylib_use" 2>>"$TMP/dylib.err"; then
    ok "driver_dynamiclib_install_name"
else
    fail "driver_dynamiclib_install_name: $(head -n 5 "$TMP/dylib.err")"
fi

if "$SLIMCC" -shared "$TMP/mylib.o" -o "$TMP/libmylib.so" 2>"$TMP/so.err" && \
   file "$TMP/libmylib.so" | grep -q "dynamically linked shared library"; then
    ok "driver_shared_library"
else
    fail "driver_shared_library: $(head -n 5 "$TMP/so.err")"
fi

# .S assembly file with preprocessor macro + .s assembly file
cat << 'EOF' > "$TMP/asm_helper.S"
#if defined(__aarch64__)
.text
.globl _asm_val
_asm_val:
    mov w0, #ASM_CONST
    ret
#endif
EOF
cat << 'EOF' > "$TMP/asm_main.c"
int asm_val(void);
int main(void) { return asm_val() == 42 ? 0 : 1; }
EOF
if "$SLIMCC" -c -DASM_CONST=42 "$TMP/asm_helper.S" -o "$TMP/asm_helper.o" 2>"$TMP/asm.err" && \
   test -f "$TMP/asm_helper.o" && \
   "$SLIMCC" -O2 "$TMP/asm_main.c" "$TMP/asm_helper.o" -o "$TMP/asm_bin" 2>>"$TMP/asm.err" && \
   "$TMP/asm_bin" 2>>"$TMP/asm.err"; then
    ok "driver_asm_S_compile_and_link"
else
    fail "driver_asm_S_compile_and_link: $(head -n 5 "$TMP/asm.err")"
fi

# Empty/guarded .S file (like zstd's huf_decompress_amd64.S on arm64)
cat << 'EOF' > "$TMP/x86_only.S"
#if defined(__x86_64__)
.text
.globl _x86_only_fn
_x86_only_fn:
    ret
#endif
EOF
if "$SLIMCC" -c "$TMP/x86_only.S" -o "$TMP/x86_only.o" 2>"$TMP/asm2.err" && \
   test -f "$TMP/x86_only.o"; then
    ok "driver_asm_S_empty_arch_guard"
else
    fail "driver_asm_S_empty_arch_guard: $(head -n 5 "$TMP/asm2.err")"
fi

echo "[slimcc-realworld] Testing -O2 loop-rotation SSA dominance C regression..."

cat << 'EOF' > "$TMP/loop_rot_dom.c"
#include <stddef.h>

/* Mirrors the loop-with-early-break pattern from hiredis/sds.c & SQLite
 * where header IV/load escapes to a merge block not dominated by the
 * normal loop exit. */
__attribute__((noinline))
int scan_until(const char *s, size_t n, char stop) {
    size_t i = 0;
    int found = 0;
    while (i < n) {
        char c = s[i];
        if (c == stop) {
            found = 1;
            break;
        }
        if (c == '!') {
            found = 2;
            break;
        }
        i++;
    }
    return (int)i * 10 + found;
}

int main(void) {
    if (scan_until("abcdef", 6, 'd') != 31) return 1;
    if (scan_until("ab!def", 6, 'z') != 22) return 2;
    if (scan_until("abcdef", 6, 'z') != 60) return 3;
    if (scan_until("", 0, 'a') != 0) return 4;
    return 0;
}
EOF
run_compile_exec "loop_rot_dom_O0" -O0 "$TMP/loop_rot_dom.c"
run_compile_exec "loop_rot_dom_O1" -O1 "$TMP/loop_rot_dom.c"
run_compile_exec "loop_rot_dom_O2" -O2 "$TMP/loop_rot_dom.c"

echo "[slimcc-realworld] Testing GNU extensions (GNU mode vs std-based mode vs strict std-based mode)..."

# Non-ISO GNU syntax/extensions must be rejected in BOTH std-based (-std=c99/c11/c17)
# and strict std-based (-std=c17 -pedantic-errors, -fstrict-iso) modes.
expect_reject_iso() {
    local name="$1"; local file="$2"
    local std
    for std in c99 c11 c17; do
        if "$SLIMCC" -O2 -std="$std" -c "$file" -o "$TMP/${name}_${std}.o" >/dev/null 2>&1; then
            fail "${name}_reject_${std} (unexpectedly accepted under -std=${std})"
            return
        fi
    done
    if "$SLIMCC" -O2 -std=c17 -pedantic-errors -c "$file" -o "$TMP/${name}_strict.o" >/dev/null 2>&1; then
        fail "${name}_reject_strict_iso (unexpectedly accepted under -std=c17 -pedantic-errors)"
        return
    fi
    if "$SLIMCC" -O2 -fstrict-iso -c "$file" -o "$TMP/${name}_fstrict.o" >/dev/null 2>&1; then
        fail "${name}_reject_fstrict_iso (unexpectedly accepted under -fstrict-iso)"
        return
    fi
    ok "${name}_rejected_in_iso_and_strict"
}

# GCC/Clang-compatible reserved __-prefixed builtins (__builtin_*, __atomic_*, __sync_*)
# are allowed in std-based mode (-std=c11/c17) AND rejected in strict std-based mode
# (-std=c* -pedantic / -pedantic-errors / -fstrict-iso).
expect_std_ok_strict_reject() {
    local name="$1"; local file="$2"
    run_compile_exec "${name}_std_c11" -O2 -std=c11 "$file"
    local flags
    for flags in "-std=c99 -pedantic-errors" "-std=c11 -pedantic" "-std=c17 -pedantic-errors" "-fstrict-iso"; do
        # shellcheck disable=SC2086
        if "$SLIMCC" -O2 $flags -c "$file" -o "$TMP/${name}_strict.o" >/dev/null 2>&1; then
            fail "${name}_reject_strict (unexpectedly accepted under ${flags})"
            return
        fi
    done
    ok "${name}_rejected_in_strict_std"
}

# 1. __extension__ (expression, top-level decl, struct/bitfield member)
cat << 'EOF' > "$TMP/ext_extension.c"
__extension__ typedef long long ext_i64;
struct Bits { __extension__ unsigned int a : 3; __extension__ unsigned int b : 5; };
int main(void) {
    __extension__ ext_i64 v = __extension__ ({ ext_i64 x = 40; x + 2; });
    struct Bits bs = { 5, 17 };
    return (v == 42 && bs.a == 5 && bs.b == 17) ? 0 : 1;
}
EOF
run_compile_exec "gnu_extension_kw" -O2 "$TMP/ext_extension.c"
expect_reject_iso "gnu_extension_kw" "$TMP/ext_extension.c"

cat << 'EOF' > "$TMP/ext_extension_expr.c"
int main(void) { int x = __extension__ 42; return x == 42 ? 0 : 1; }
EOF
expect_reject_iso "gnu_extension_expr" "$TMP/ext_extension_expr.c"

# 2. __int128 / unsigned __int128 / __SIZEOF_INT128__
cat << 'EOF' > "$TMP/ext_int128.c"
#if !defined(__SIZEOF_INT128__) || __SIZEOF_INT128__ != 16
#error "__SIZEOF_INT128__ must be 16 in GNU mode"
#endif
static __int128 g_neg = -5;
static unsigned __int128 g_pos = 42;
__attribute__((noinline))
unsigned __int128 mul128(unsigned long long a, unsigned long long b) {
    return (unsigned __int128)a * (unsigned __int128)b;
}
int main(void) {
    __int128 a = 1;
    a <<= 70;
    __uint128_t b = (__uint128_t)a >> 70;
    __uint128_t p = mul128(1000000000000ULL, 1000000000000ULL);
    unsigned long long q = (unsigned long long)(p / 1000000000000ULL);
    if (b != 1 || q != 1000000000000ULL) return 1;
    if (g_neg + 5 != 0 || g_pos != 42) return 2;
    if (sizeof(__int128) != 16 || _Alignof(__int128) != 16) return 3;
    return 0;
}
EOF
run_compile_exec "gnu_int128" -O2 "$TMP/ext_int128.c"
expect_reject_iso "gnu_int128" "$TMP/ext_int128.c"

# Verify macros/feature queries in std-based mode (-std=c11) vs strict std-based mode
cat << 'EOF' > "$TMP/std_mode_macros.c"
#ifdef __SIZEOF_INT128__
#error "__SIZEOF_INT128__ must not be defined in -std=c11"
#endif
#if __has_attribute(constructor) || __has_attribute(destructor) || __has_attribute(transparent_union)
#error "GNU attributes must not be reported in -std=c11"
#endif
#ifndef __ATOMIC_RELAXED
#error "__ATOMIC_RELAXED should be defined in GCC/Clang-compatible -std=c11"
#endif
#if !__has_builtin(__builtin_clz) || !__has_builtin(__atomic_load_n) || !__has_builtin(__sync_fetch_and_add)
#error "Reserved builtins should be reported by __has_builtin in -std=c11"
#endif
int main(void) { return 0; }
EOF
run_compile_exec "std_c11_macros" -O2 -std=c11 "$TMP/std_mode_macros.c"

cat << 'EOF' > "$TMP/iso_no_gnu_macros.c"
#ifdef __SIZEOF_INT128__
#error "__SIZEOF_INT128__ defined in strict ISO mode"
#endif
#ifdef __ATOMIC_RELAXED
#error "__ATOMIC_RELAXED defined in strict ISO mode"
#endif
#if __has_builtin(__builtin_clz) || __has_builtin(__builtin_bswap32) || \
    __has_builtin(__builtin_memcpy) || __has_builtin(__atomic_load_n) || \
    __has_builtin(__sync_fetch_and_add)
#error "GNU __has_builtin returned 1 in strict ISO mode"
#endif
#if __has_attribute(constructor) || __has_attribute(destructor) || __has_attribute(transparent_union)
#error "GNU constructor/destructor/transparent_union __has_attribute returned 1 in strict ISO mode"
#endif
int main(void) { return 0; }
EOF
run_compile_exec "strict_c99_no_gnu_macros" -O2 -std=c99 -pedantic-errors "$TMP/iso_no_gnu_macros.c"
run_compile_exec "strict_c17_no_gnu_macros" -O2 -std=c17 -pedantic-errors "$TMP/iso_no_gnu_macros.c"
run_compile_exec "strict_fstrict_no_gnu_macros" -O2 -fstrict-iso "$TMP/iso_no_gnu_macros.c"

# 3. __VA_OPT__ in GNU17 (allowed) vs strict C99/C17 (not special)
cat << 'EOF' > "$TMP/ext_va_opt.c"
#define SUM1(a, ...) sum2(a __VA_OPT__(+) __VA_ARGS__)
static int sum2(int x) { return x; }
int main(void) {
    return (SUM1(42) == 42 && SUM1(40, 2) == 42) ? 0 : 1;
}
EOF
run_compile_exec "gnu_va_opt_gnu17" -O2 -std=gnu17 "$TMP/ext_va_opt.c"
run_compile_exec "iso_va_opt_c23"   -O2 -std=c23   "$TMP/ext_va_opt.c"
expect_reject_iso "gnu_va_opt" "$TMP/ext_va_opt.c"

# 4. GNU designated initializer { field: val }
cat << 'EOF' > "$TMP/ext_gnu_desg.c"
struct Pair { int a, b; };
union U { int i; long l; };
int main(void) {
    struct Pair p = { b: 40, a: 2 };
    union U u = { l: 42L };
    return (p.a + p.b == 42 && u.l == 42L) ? 0 : 1;
}
EOF
run_compile_exec "gnu_designated_init" -O2 "$TMP/ext_gnu_desg.c"
expect_reject_iso "gnu_designated_init" "$TMP/ext_gnu_desg.c"

# 5. GNU cast to union (union U)expr
cat << 'EOF' > "$TMP/ext_cast_union.c"
union U { int i; double d; };
int main(void) {
    union U a = (union U)42;
    union U b = (union U)3.5;
    return (a.i == 42 && b.d == 3.5) ? 0 : 1;
}
EOF
run_compile_exec "gnu_cast_to_union" -O2 "$TMP/ext_cast_union.c"
expect_reject_iso "gnu_cast_to_union" "$TMP/ext_cast_union.c"

# 6. __attribute__((constructor)) / __attribute__((destructor))
cat << 'EOF' > "$TMP/ext_ctor_dtor.c"
#if !__has_attribute(constructor) || !__has_attribute(destructor)
#error "constructor/destructor attribute should be reported in GNU mode"
#endif
static int state = 0;
__attribute__((constructor)) static void init_fn(void) { state += 40; }
__attribute__((constructor(101))) static void init_fn2(void) { state += 2; }
__attribute__((destructor)) static void fini_fn(void) { (void)state; }
int main(void) { return state == 42 ? 0 : 1; }
EOF
run_compile_exec "gnu_ctor_dtor" -O2 "$TMP/ext_ctor_dtor.c"
expect_reject_iso "gnu_ctor_dtor" "$TMP/ext_ctor_dtor.c"

# 7. Trivial inline asm barriers & hints
cat << 'EOF' > "$TMP/ext_inline_asm.c"
int main(void) {
    int x = 42;
    __asm__ __volatile__ ("" ::: "memory");
    __asm__ __volatile__ ("isb" ::: "memory");
    __asm__ __volatile__ ("nop");
    __asm__ __volatile__ ("yield");
    __asm__ __volatile__ ("prfm pldl1keep, %0" :: "Q"(*(const char *)&x));
    return x == 42 ? 0 : 1;
}
EOF
run_compile_exec "gnu_inline_asm_barriers_hints" -O2 "$TMP/ext_inline_asm.c"
expect_reject_iso "gnu_inline_asm_barriers_hints" "$TMP/ext_inline_asm.c"

# 8. Bit-manipulation & bswap builtins (runtime + compile-time constant expr)
cat << 'EOF' > "$TMP/ext_bit_builtins.c"
#include <stdint.h>
#if !__has_builtin(__builtin_clz) || !__has_builtin(__builtin_bswap64)
#error "bit builtins should be reported by __has_builtin in GNU mode"
#endif
enum {
    C_CLZ = __builtin_clz(1u),
    C_CTZ = __builtin_ctz(8u),
    C_POP = __builtin_popcount(0xF0Fu),
    C_BS16 = __builtin_bswap16(0x1234u),
    C_BS32 = __builtin_bswap32(0x12345678u),
};
static volatile unsigned int vu = 0x00100000u;
static volatile unsigned long long vull = 0x0123456789ABCDEFULL;
int main(void) {
    if (C_CLZ != 31 || C_CTZ != 3 || C_POP != 8 || C_BS16 != 0x3412 || C_BS32 != 0x78563412)
        return 1;
    if (__builtin_clz(vu) != 11) return 2;
    if (__builtin_ctz(vu) != 20) return 3;
    if (__builtin_popcount(vu | 7u) != 4) return 4;
    if (__builtin_clzll(1ULL << 60) != 3) return 5;
    if (__builtin_ctzll(1ULL << 40) != 40) return 6;
    if (__builtin_popcountll(0xFF00FF00FFULL) != 24) return 7;
    if (__builtin_ffs(0) != 0 || __builtin_ffs(0x10) != 5) return 8;
    if (__builtin_ffsll(0) != 0 || __builtin_ffsll(1ULL << 40) != 41) return 9;
    if (__builtin_parity(0x7u) != 1 || __builtin_parity(0x3u) != 0) return 10;
    if (__builtin_bswap16(0xABCDu) != 0xCDABu) return 11;
    if (__builtin_bswap32(0x12345678u) != 0x78563412u) return 12;
    if (__builtin_bswap64(vull) != 0xEFCDAB8967452301ULL) return 13;
    return 0;
}
EOF
run_compile_exec "gnu_bit_builtins" -O2 "$TMP/ext_bit_builtins.c"
expect_std_ok_strict_reject "gnu_bit_builtins" "$TMP/ext_bit_builtins.c"

# 9. Utility & libc builtins
cat << 'EOF' > "$TMP/ext_libc_builtins.c"
int main(void) {
    char a[16], b[16] = "hello";
    __builtin_prefetch(b, 0, 3);
    if (0) __builtin_trap();
    __builtin_bzero(a, sizeof(a));
    if (a[0] != 0 || a[15] != 0) return 1;
    __builtin_memcpy(a, b, 6);
    if (__builtin_memcmp(a, "hello", 6) != 0) return 2;
    if (__builtin_strlen(a) != 5) return 3;
    if (__builtin_strcmp(a, "hello") != 0) return 4;
    if (__builtin_abs(-42) != 42) return 5;
    if (__builtin_fabs(-3.25) != 3.25) return 6;
    double inf = __builtin_inf();
    double nanv = __builtin_nan("");
    if (!(inf > 1e300) || (nanv == nanv)) return 7;
    return 0;
}
EOF
run_compile_exec "gnu_libc_builtins" -O2 "$TMP/ext_libc_builtins.c"
expect_std_ok_strict_reject "gnu_libc_builtins" "$TMP/ext_libc_builtins.c"

# 10. GNU/Clang __atomic_* builtins
cat << 'EOF' > "$TMP/ext_atomic_builtins.c"
#if !defined(__ATOMIC_RELAXED) || !defined(__ATOMIC_SEQ_CST)
#error "__ATOMIC_* macros missing in GNU mode"
#endif
int main(void) {
    int x = 10, out = 0, exp = 15;
    __atomic_store_n(&x, 12, __ATOMIC_RELEASE);
    if (__atomic_load_n(&x, __ATOMIC_ACQUIRE) != 12) return 1;
    if (__atomic_fetch_add(&x, 3, __ATOMIC_SEQ_CST) != 12) return 2;
    if (x != 15) return 3;
    if (__atomic_add_fetch(&x, 5, __ATOMIC_SEQ_CST) != 20) return 4;
    if (__atomic_sub_fetch(&x, 5, __ATOMIC_SEQ_CST) != 15) return 5;
    if (!__atomic_compare_exchange_n(&x, &exp, 42, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 6;
    if (x != 42) return 7;
    if (__atomic_exchange_n(&x, 99, __ATOMIC_ACQ_REL) != 42) return 8;
    __atomic_load(&x, &out, __ATOMIC_SEQ_CST);
    if (out != 99) return 9;
    int nv = 0x0F;
    __atomic_store(&x, &nv, __ATOMIC_SEQ_CST);
    if (__atomic_fetch_nand(&x, 0x03, __ATOMIC_SEQ_CST) != 0x0F) return 10;
    if (x != ~(0x0F & 0x03)) return 11;
    unsigned char flag = 0;
    if (__atomic_test_and_set(&flag, __ATOMIC_ACQUIRE) != 0 || flag != 1) return 12;
    __atomic_clear(&flag, __ATOMIC_RELEASE);
    if (flag != 0) return 13;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 0;
}
EOF
run_compile_exec "gnu_atomic_builtins" -O2 "$TMP/ext_atomic_builtins.c"
expect_std_ok_strict_reject "gnu_atomic_builtins" "$TMP/ext_atomic_builtins.c"

# 11. Legacy GCC __sync_* builtins
cat << 'EOF' > "$TMP/ext_sync_builtins.c"
int main(void) {
    int x = 10;
    if (__sync_fetch_and_add(&x, 5) != 10 || x != 15) return 1;
    if (__sync_add_and_fetch(&x, 5) != 20 || x != 20) return 2;
    if (__sync_sub_and_fetch(&x, 2) != 18 || x != 18) return 3;
    if (!__sync_bool_compare_and_swap(&x, 18, 42) || x != 42) return 4;
    if (__sync_bool_compare_and_swap(&x, 18, 99) || x != 42) return 5;
    if (__sync_val_compare_and_swap(&x, 42, 77) != 42 || x != 77) return 6;
    if (__sync_lock_test_and_set(&x, 1) != 77 || x != 1) return 7;
    __sync_lock_release(&x);
    if (x != 0) return 8;
    __sync_synchronize();
    return 0;
}
EOF
run_compile_exec "gnu_sync_builtins" -O2 "$TMP/ext_sync_builtins.c"
expect_std_ok_strict_reject "gnu_sync_builtins" "$TMP/ext_sync_builtins.c"

# 12. stdlib.h realloc shim must NOT clobber struct members or local identifiers
cat << 'EOF' > "$TMP/realloc_member.c"
#include <stdlib.h>
#include <stddef.h>

typedef struct {
    void *ctx;
    void *(*realloc)(void *ctx, void *ptr, size_t old_sz, size_t new_sz);
} CustomAlloc;

static void *my_realloc4(void *ctx, void *ptr, size_t old_sz, size_t new_sz) {
    (void)old_sz;
    int *calls = (int *)ctx;
    (*calls)++;
    return realloc(ptr, new_sz);
}

int main(void) {
    int calls = 0;
    CustomAlloc alc = { &calls, my_realloc4 };
    char *p = (char *)alc.realloc(alc.ctx, NULL, 0, 32);
    if (!p || calls != 1) return 1;
    p[0] = 42;
    p = (char *)alc.realloc(alc.ctx, p, 32, 64);
    if (!p || p[0] != 42 || calls != 2) return 2;
    /* Direct 0-length realloc still frees and returns NULL */
    void *z = realloc(p, 0);
    if (z != NULL) return 3;
    /* Local variable named realloc must work too */
    int realloc = 7;
    if (realloc != 7) return 4;
    return 0;
}
EOF
run_compile_exec "stdlib_realloc_member_gnu" -O2 "$TMP/realloc_member.c"
run_compile_exec "stdlib_realloc_member_c17_strict" -O2 -std=c17 -pedantic-errors "$TMP/realloc_member.c"

# 13. __attribute__((transparent_union)) (all placements + runtime + ISO rejection)
cat << 'EOF' > "$TMP/ext_transparent_union.c"
#include <stddef.h>
#if !__has_attribute(transparent_union)
#error "transparent_union should be reported in GNU mode"
#endif

typedef union {
    int *ip;
    long *lp;
    const char *cp;
} TransPtr __attribute__((__transparent_union__));

union __attribute__((transparent_union)) TransVal {
    int *ip;
    void *vp;
};

static int read_int(TransPtr u) { return u.ip ? *u.ip : -1; }
static long read_long(TransPtr u) { return u.lp ? *u.lp : -2L; }
static char read_ch(TransPtr u) { return u.cp ? u.cp[0] : '?'; }
static int read_val(union TransVal u) { return u.ip ? *u.ip : 99; }

int main(void) {
    int a = 42;
    long b = 1000L;
    const char *s = "Z";
    if (read_int(&a) != 42) return 1;
    if (read_long(&b) != 1000L) return 2;
    if (read_ch(s) != 'Z') return 3;
    if (read_int(NULL) != -1) return 4;
    if (read_val(&a) != 42) return 5;
    if (read_val((void *)&a) != 42) return 6;
    if (read_val(0) != 99) return 7;
    return 0;
}
EOF
run_compile_exec "gnu_transparent_union" -O2 "$TMP/ext_transparent_union.c"
expect_reject_iso "gnu_transparent_union" "$TMP/ext_transparent_union.c"

# 14. macOS <dispatch/dispatch.h> (system-header transparent_union works in all modes)
cat << 'EOF' > "$TMP/macos_dispatch.c"
#include <dispatch/dispatch.h>
int main(void) {
    dispatch_queue_t q = dispatch_queue_create("com.pirc.test", NULL);
    if (!q) return 1;
    dispatch_release(q);
    return 0;
}
EOF
run_compile_exec "macos_dispatch_gnu" -O2 "$TMP/macos_dispatch.c"
run_compile_exec "macos_dispatch_c17_strict" -O2 -std=c17 -pedantic-errors "$TMP/macos_dispatch.c"

# 15. macOS Framework header resolution (-F custom framework + SDK CoreFoundation/SystemConfiguration)
mkdir -p "$TMP/fw/FakeFW.framework/Headers"
cat << 'EOF' > "$TMP/fw/FakeFW.framework/Headers/FakeFW.h"
#define FAKE_FW_VALUE 42
EOF
cat << 'EOF' > "$TMP/framework_hdrs.c"
#if !__has_include(<FakeFW/FakeFW.h>)
#error "__has_include failed for -F framework header"
#endif
#if !__has_include(<CoreFoundation/CoreFoundation.h>)
#error "__has_include failed for SDK CoreFoundation framework"
#endif
#include <FakeFW/FakeFW.h>
#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SCNetworkConfiguration.h>
int main(void) {
    CFByteOrder bo = CFByteOrderGetCurrent();
    if (FAKE_FW_VALUE != 42) return 1;
    if (bo != CFByteOrderLittleEndian && bo != CFByteOrderBigEndian) return 2;
    return 0;
}
EOF
run_compile_exec "macos_framework_headers" -O2 -F "$TMP/fw" "$TMP/framework_hdrs.c" -framework CoreFoundation -framework SystemConfiguration
run_compile_exec "macos_framework_headers_c17_strict" -O2 -std=c17 -pedantic-errors -F "$TMP/fw" "$TMP/framework_hdrs.c" -framework CoreFoundation -framework SystemConfiguration

echo ""
echo "[slimcc-realworld] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
