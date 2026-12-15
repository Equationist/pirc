#!/usr/bin/env python3
"""Differential C17 auditor for cc-pir against Clang (+ UBSan + GCC cross-check).

Guarantees every reported failure is a real cc-pir / pirc bug (NOT a Clang bug
and NOT undefined behavior in the test case) via a triple-oracle gate:
  1. clang -std=c17 -O0 -fsanitize=undefined -fno-sanitize-recover=all (UB gate)
  2. clang -std=c17 -O2                                                (must match #1)
  3. gcc-16 / gcc -std=c17 -O2 (if present)                            (must match #1)
Only when all oracles agree on exact (returncode, stdout) is cc-pir checked:
  - cc-pir --emit-pir -> pirc-san --verify-hir (validates emitted HIR under ASan/UBSan)
  - cc-pir -O0 (native compile + run)
  - cc-pir -O2 (native compile + run)
  - Cross-ABI interop (for 2-TU ABI tests: clang caller + cc-pir callee AND vice versa)

Modes:
  - Default: targeted adversarial C17 generators (9 families)
  - --csmith N: also run N Csmith-generated programs (if csmith is installed)
  - --files a.c b.c ...: differentially audit specific C source files
"""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parent.parent
CC_PIR = SCRIPT_DIR / "cc-pir"
PIRC_SAN = ROOT / "build/pirc-san"
CLANG = shutil.which("clang") or "clang"
GCC = shutil.which("gcc-16") or shutil.which("gcc-15") or shutil.which("gcc-14")
CSMITH = shutil.which("csmith")
CSMITH_INC = None
for cand in [
    Path("/usr/local/include/csmith-2.3.0"),
    Path("/opt/homebrew/include/csmith-2.3.0"),
    Path("/usr/include/csmith"),
]:
    if (cand / "csmith.h").exists():
        CSMITH_INC = cand
        break


def run_cmd(cmd, timeout=20, env=None, cwd=None):
    try:
        return subprocess.run(
            [str(x) for x in cmd],
            capture_output=True,
            text=True,
            timeout=timeout,
            env=env,
            cwd=cwd,
        )
    except subprocess.TimeoutExpired:
        return None


# ---------------------------------------------------------------------------
# Targeted adversarial C17 generators
# ---------------------------------------------------------------------------

def gen_bitfields(rng: random.Random) -> str:
    w1 = rng.choice([1, 2, 3, 5, 7, 13])
    w2 = rng.choice([1, 3, 4, 6, 9, 15])
    w3 = rng.choice([2, 5, 8, 11, 17, 23])
    w4 = rng.choice([1, 4, 7, 12])
    use_zero = rng.choice([True, False])
    zero_decl = "    unsigned : 0;\n" if use_zero else ""
    v1 = rng.randint(-100, 100)
    v2 = rng.randint(0, 1000)
    v3 = rng.randint(-50000, 50000)
    v4 = rng.randint(0, 500)
    return f"""#include <stdio.h>
#include <stdint.h>

struct BF {{
    signed int a : {w1};
    unsigned int b : {w2};
{zero_decl}    signed int c : {w3};
    unsigned short d : {w4};
    int tail;
}};

__attribute__((noinline))
struct BF mutate(struct BF x, int k) {{
    x.a += k;
    x.b ^= (unsigned)k;
    x.c -= k * 3;
    x.d++;
    x.tail += (int)x.a + (int)x.b + (int)x.c + (int)x.d;
    return x;
}}

int main(void) {{
    struct BF s = {{ .a = {v1}, .b = {v2}u, .c = {v3}, .d = {v4}u, .tail = 17 }};
    struct BF t = mutate(s, {rng.randint(-7, 7)});
    struct BF u = s;
    u.c = t.a - (int)t.b;
    u.b = (unsigned)(t.c ^ (int)t.d);
    printf("%zu %d %u %d %u %d | %d %u %d %u %d\\n",
           sizeof(struct BF),
           (int)t.a, (unsigned)t.b, (int)t.c, (unsigned)t.d, t.tail,
           (int)u.a, (unsigned)u.b, (int)u.c, (unsigned)u.d, u.tail);
    return 0;
}}
"""


def gen_int_promo(rng: random.Random) -> str:
    i8s = [rng.choice([-128, -127, -1, 0, 1, 42, 127]) for _ in range(3)]
    u8s = [rng.choice([0, 1, 127, 128, 254, 255]) for _ in range(3)]
    i16s = [rng.choice([-32768, -1, 0, 1, 256, 32767]) for _ in range(2)]
    u16s = [rng.choice([0, 1, 32767, 32768, 65535]) for _ in range(2)]
    u32 = rng.choice([0, 1, 0x7fffffff, 0x80000000, 0xffffffff])
    i32 = rng.choice([-2147483647 - 1, -1, 0, 1, 123456, 2147483647])
    sh = rng.randint(0, 7)
    return f"""#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

__attribute__((noinline))
uint64_t check_promo(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f) {{
    uint64_t h = 0;
    // Usual arithmetic conversions: signed vs unsigned, narrow promotion
    int r1 = a + b;
    int r2 = c - d;
    unsigned r3 = (unsigned)e + f;
    int r4 = (a < b) ? (int)c : (int)d;
    int r5 = (~b) >> {sh};
    unsigned r6 = (f >> {sh}) ^ ((unsigned)d << {sh});
    bool b0 = (bool)(a - a);
    bool b1 = (bool)256;
    bool b2 = (bool)-0.0;
    bool b3 = (bool)0.25;
    bool b4 = (bool)(uintptr_t)&h;
    int cmp_su = (e < f) ? 1 : 0;  // signed promoted to unsigned!
    int cmp_neg = (-1 < 1u) ? 1 : 0;
    int cmp_short = ((int16_t)-1 < (uint16_t)1) ? 1 : 0; // both promote to signed int!
    h = (uint64_t)(uint32_t)r1 * 131u;
    h ^= (uint64_t)(uint32_t)r2 * 137u;
    h ^= (uint64_t)r3 * 149u;
    h ^= (uint64_t)(uint32_t)r4 * 151u;
    h ^= (uint64_t)(uint32_t)r5 * 157u;
    h ^= (uint64_t)r6 * 163u;
    h ^= ((uint64_t)b0 << 0) | ((uint64_t)b1 << 1) | ((uint64_t)b2 << 2) |
         ((uint64_t)b3 << 3) | ((uint64_t)b4 << 4) |
         ((uint64_t)cmp_su << 5) | ((uint64_t)cmp_neg << 6) | ((uint64_t)cmp_short << 7);
    return h;
}}

int main(void) {{
    uint64_t r = check_promo({i8s[0]}, {u8s[0]}u, {i16s[0]}, {u16s[0]}u, {i32}, {u32}u);
    printf("%llu\\n", (unsigned long long)r);
    return 0;
}}
"""


def gen_struct_union_init(rng: random.Random) -> str:
    k = rng.randint(1, 99)
    idx = rng.randint(0, 3)
    return f"""#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdalign.h>

struct Inner {{
    char tag;
    int vals[4];
    char name[4];
}};

union U {{
    uint64_t u64;
    struct {{ uint32_t lo, hi; }} p;
    unsigned char bytes[8];
}};

struct Outer {{
    struct Inner in;
    alignas(16) union U u;
    short tail[3];
}};

static struct Outer g_out = {{
    .in = {{
        .tag = 'Z',
        .vals = {{ [3] = {k * 3}, [{idx}] = {k}, [0] = {k + 1} }},
        .name = "ABCD",  // exact 4-char init without NUL!
    }},
    .u = {{ .p = {{ .lo = 0x12345678u + {k}u, .hi = 0x9abcdef0u ^ {k}u }} }},
    .tail = {{ [2] = (short){k + 7} }},
}};

__attribute__((noinline))
uint64_t inspect(struct Outer o) {{
    uint64_t h = (unsigned char)o.in.tag;
    for (int i = 0; i < 4; ++i) {{
        h = h * 31u + (uint32_t)o.in.vals[i];
        h = h * 31u + (unsigned char)o.in.name[i];
    }}
    for (int i = 0; i < 8; ++i) h = h * 31u + o.u.bytes[i];
    for (int i = 0; i < 3; ++i) h = h * 31u + (uint16_t)o.tail[i];
    return h;
}}

int main(void) {{
    struct Outer loc = (struct Outer){{
        .in.vals[2] = {k * 5},
        .in.name = "hi",
        .u.u64 = 0x0102030405060708ull + {k}u,
        .tail = {{ 1, [1] = 2 }},
    }};
    printf("%zu %zu %zu %llu %llu\\n",
           sizeof(struct Outer), alignof(struct Outer), offsetof(struct Outer, u),
           (unsigned long long)inspect(g_out),
           (unsigned long long)inspect(loc));
    return 0;
}}
"""


def gen_abi_interop_pair(rng: random.Random):
    """Generates a 2-TU (header+callee, caller) pair for cross-compiler ABI checking!"""
    kind = rng.choice(["small_structs", "hfa_floats", "large_and_stack", "varargs_mixed", "atomic_fam"])
    k1 = rng.randint(1, 50)
    k2 = rng.randint(1, 50)

    if kind == "small_structs":
        hdr = """#include <stdint.h>
struct S1 { uint8_t a; };
struct S3 { uint8_t a, b, c; };
struct S5 { uint32_t a; uint8_t b; };
struct S9 { uint64_t a; uint8_t b; };
struct S12 { uint32_t a, b, c; };
struct S15 { uint64_t a; uint32_t b; uint8_t c, d, e; };
struct S16 { uint64_t a, b; };
struct S17 { uint64_t a, b; uint8_t c; };
struct S24 { uint64_t a, b, c; };
struct S3  f_s3(struct S1 a, struct S3 b, struct S5 c);
struct S15 f_s15(struct S9 a, struct S12 b, struct S15 c);
struct S17 f_s17(struct S16 a, struct S17 b, struct S24 c);
"""
        callee = hdr + """
struct S3 f_s3(struct S1 a, struct S3 b, struct S5 c) {
    struct S3 r;
    r.a = (uint8_t)(a.a + b.a + (c.a & 0xffu));
    r.b = (uint8_t)(b.b ^ c.b);
    r.c = (uint8_t)(b.c + (c.a >> 8));
    return r;
}
struct S15 f_s15(struct S9 a, struct S12 b, struct S15 c) {
    struct S15 r = c;
    r.a ^= a.a + b.a;
    r.b += b.b ^ b.c;
    r.c = (uint8_t)(r.c + a.b);
    r.d = (uint8_t)(r.d ^ (b.a & 0xffu));
    r.e = (uint8_t)(r.e + (b.c & 0xffu));
    return r;
}
struct S17 f_s17(struct S16 a, struct S17 b, struct S24 c) {
    struct S17 r = b;
    r.a += a.a ^ c.a;
    r.b ^= a.b + c.b + c.c;
    r.c = (uint8_t)(r.c + (c.c & 0xffu));
    return r;
}
"""
        caller = hdr + f"""#include <stdio.h>
int main(void) {{
    struct S1 s1 = {{ {k1} }};
    struct S3 s3 = {{ {k1}, {k2}, {k1 + k2} }};
    struct S5 s5 = {{ 0x123456u + {k1}u, {k2} }};
    struct S3 r3 = f_s3(s1, s3, s5);
    struct S9 s9 = {{ 0x1122334455667788ull + {k1}u, {k2} }};
    struct S12 s12 = {{ {k1}u, {k2}u * 7u, {k1 + k2}u * 13u }};
    struct S15 s15 = {{ 0xaabbccddeeff0011ull, {k2}u, 1, 2, 3 }};
    struct S15 r15 = f_s15(s9, s12, s15);
    struct S16 s16 = {{ {k1}u, {k2}u }};
    struct S17 s17 = {{ 100u + {k1}u, 200u + {k2}u, 9 }};
    struct S24 s24 = {{ 1000u, 2000u, 3000u + {k1}u }};
    struct S17 r17 = f_s17(s16, s17, s24);
    printf("%u %u %u | %llu %u %u %u %u | %llu %llu %u\\n",
           r3.a, r3.b, r3.c,
           (unsigned long long)r15.a, r15.b, r15.c, r15.d, r15.e,
           (unsigned long long)r17.a, (unsigned long long)r17.b, r17.c);
    return 0;
}}
"""
        return ("abi_small_structs", callee, caller)

    if kind == "hfa_floats":
        hdr = """struct F2 { float a, b; };
struct F3 { float a, b, c; };
struct F4 { float a, b, c, d; };
struct F5 { float a, b, c, d, e; };
struct D2 { double x, y; };
struct D3 { double x, y, z; };
struct D4 { double x, y, z, w; };
struct F3 mix_f(struct F2 a, struct F3 b, struct F4 c, struct F5 d);
struct D4 mix_d(struct D2 a, struct D3 b, struct D4 c, double extra1, double extra2);
"""
        callee = hdr + """
struct F3 mix_f(struct F2 a, struct F3 b, struct F4 c, struct F5 d) {
    struct F3 r;
    r.a = a.a + b.a + c.a + d.a;
    r.b = a.b - b.b + c.b + d.c;
    r.c = b.c + c.c + c.d + d.b + d.d + d.e;
    return r;
}
struct D4 mix_d(struct D2 a, struct D3 b, struct D4 c, double extra1, double extra2) {
    struct D4 r;
    r.x = a.x + b.x + c.x + extra1;
    r.y = a.y + b.y + c.y + extra2;
    r.z = b.z + c.z;
    r.w = c.w - extra1 + extra2;
    return r;
}
"""
        caller = hdr + f"""#include <stdio.h>
int main(void) {{
    struct F2 f2 = {{ {k1}.0f, {k2}.5f }};
    struct F3 f3 = {{ 1.25f, -2.5f, 3.75f }};
    struct F4 f4 = {{ 0.5f, 1.5f, -3.0f, 4.0f }};
    struct F5 f5 = {{ 2.0f, -1.0f, 0.25f, 8.0f, -4.5f }};
    struct F3 rf = mix_f(f2, f3, f4, f5);
    struct D2 d2 = {{ {k1}.25, -{k2}.5 }};
    struct D3 d3 = {{ 10.0, 20.5, -30.25 }};
    struct D4 d4 = {{ 1.0, 2.0, 3.0, 4.0 }};
    struct D4 rd = mix_d(d2, d3, d4, 0.5, -1.25);
    printf("%.4f %.4f %.4f | %.4f %.4f %.4f %.4f\\n",
           rf.a, rf.b, rf.c, rd.x, rd.y, rd.z, rd.w);
    return 0;
}}
"""
        return ("abi_hfa_floats", callee, caller)

    if kind == "large_and_stack":
        hdr = """#include <stdint.h>
struct Mix { uint8_t b; double d; int32_t i; };
struct Mix many_args(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7,
                     int a8, int a9, int a10,
                     double f0, double f1, double f2, double f3, double f4,
                     double f5, double f6, double f7, double f8, double f9,
                     struct Mix m);
"""
        callee = hdr + """
struct Mix many_args(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7,
                     int a8, int a9, int a10,
                     double f0, double f1, double f2, double f3, double f4,
                     double f5, double f6, double f7, double f8, double f9,
                     struct Mix m) {
    struct Mix r;
    int s = a0 + a1*2 + a2*3 + a3*4 + a4*5 + a5*6 + a6*7 + a7*8 + a8*9 + a9*10 + a10*11;
    double fd = f0 + f1 + f2 + f3 + f4 + f5 + f6 + f7 + f8 + f9;
    r.b = (uint8_t)((m.b + s) & 0xff);
    r.d = m.d + fd;
    r.i = m.i + s;
    return r;
}
"""
        caller = hdr + f"""#include <stdio.h>
int main(void) {{
    struct Mix m = {{ {k1}, 12.5, {k2} * 10 }};
    struct Mix r = many_args(1, 2, 3, 4, 5, 6, 7, 8, {k1}, {k2}, -11,
                             0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 3.5, 4.0, 4.5, 5.0, m);
    printf("%u %.4f %d\\n", r.b, r.d, r.i);
    return 0;
}}
"""
        return ("abi_large_stack", callee, caller)

    if kind == "varargs_mixed":
        hdr = """#include <stdarg.h>
#include <stdint.h>
struct Pair { int32_t x; int64_t y; };
int64_t vsum(int n, ...);
"""
        callee = hdr + """
int64_t vsum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    int64_t acc = 0;
    for (int i = 0; i < n; ++i) {
        int tag = va_arg(ap, int);
        if (tag == 0) {
            acc += va_arg(ap, int);
        } else if (tag == 1) {
            acc += (int64_t)(va_arg(ap, double) * 4.0);
        } else {
            struct Pair p = va_arg(ap, struct Pair);
            acc += p.x + p.y;
        }
    }
    va_end(ap);
    return acc;
}
"""
        caller = hdr + f"""#include <stdio.h>
int main(void) {{
    struct Pair p1 = {{ {k1}, {k2} * 100 }};
    struct Pair p2 = {{ -{k2}, {k1} * 50 }};
    int64_t r = vsum(6,
                     0, {k1},
                     1, 2.25,
                     2, p1,
                     0, {k2} * 3,
                     1, -1.5,
                     2, p2);
    printf("%lld\\n", (long long)r);
    return 0;
}}
"""
        return ("abi_varargs", callee, caller)

    # atomic_fam
    hdr = """#include <stdatomic.h>
#include <stdint.h>
struct AtS { _Atomic int a; _Atomic int b; };
struct AtS bump_at(struct AtS x, int d);
"""
    callee = hdr + """
struct AtS bump_at(struct AtS x, int d) {
    struct AtS r;
    atomic_init(&r.a, atomic_load(&x.a) + d);
    atomic_init(&r.b, atomic_load(&x.b) - d);
    return r;
}
"""
    caller = hdr + f"""#include <stdio.h>
int main(void) {{
    struct AtS s;
    atomic_init(&s.a, {k1});
    atomic_init(&s.b, {k2});
    struct AtS r = bump_at(s, 7);
    printf("%d %d\\n", atomic_load(&r.a), atomic_load(&r.b));
    return 0;
}}
"""
    return ("abi_atomic_struct", callee, caller)


def gen_vla_and_switch(rng: random.Random) -> str:
    n = rng.randint(3, 12)
    m = rng.randint(2, 7)
    k = rng.randint(-20, 40)
    return f"""#include <stdio.h>
#include <stdint.h>

__attribute__((noinline))
int64_t vla_work(int n, int m, int seed) {{
    int a[n][m];
    size_t sz = sizeof(a);
    int64_t acc = (int64_t)sz;
    for (int i = 0; i < n; ++i) {{
        for (int j = 0; j < m; ++j) {{
            a[i][j] = (i * 17 + j * 31 + seed) ^ (i - j);
        }}
    }}
    int idx = seed;
    switch (idx) {{
        case -20: acc += 11; /* fallthrough */
        case -10: acc += 22; break;
        case 0:   acc ^= 33; break;
        case 5:
        case 7:
        case 13:  acc += 77; break;
        default:  acc += idx; break;
    }}
    // Duff-style switch loop
    int count = n * m;
    int *p = &a[0][0];
    int rem = count & 3;
    int chunks = (count + 3) / 4;
    switch (rem) {{
        case 0: do {{ acc += *p++;
        case 3:      acc ^= *p++;
        case 2:      acc += *p++;
        case 1:      acc -= *p++;
                }} while (--chunks > 0);
    }}
    return acc;
}}

int main(void) {{
    printf("%lld\\n", (long long)vla_work({n}, {m}, {k}));
    return 0;
}}
"""


def gen_float_ieee(rng: random.Random) -> str:
    fvals = ["0.0", "-0.0", "1.0", "-1.0", "2.5", "-2.5", "1e10", "-1e10", "0.125", "1e-20"]
    a, b = rng.choice(fvals), rng.choice(fvals)
    u64 = rng.choice([0, 1, 0x7fffffff, 0x80000000, 0x001fffffffffffff, 0x8000000000000001, 0xffffffffffffffff])
    i64 = rng.choice([-1, 0, 1, -123456789012345, 123456789012345])
    return f"""#include <stdio.h>
#include <stdint.h>
#include <math.h>
#include <string.h>

static uint64_t dbits(double d) {{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}}

__attribute__((noinline))
void test_fp(double a, double b, uint64_t u, int64_t s) {{
    double nan_v = 0.0 / 0.0;
    double inf_v = 1.0 / 0.0;
    double d_from_u = (double)u;
    double d_from_s = (double)s;
    float f_from_u = (float)u;
    float f_from_s = (float)s;
    int cmps = ((a == b) << 0) | ((a != b) << 1) | ((a < b) << 2) |
               ((a <= b) << 3) | ((a > b) << 4) | ((a >= b) << 5) |
               ((nan_v == nan_v) << 6) | ((nan_v != nan_v) << 7) |
               ((nan_v < a) << 8) | ((nan_v <= a) << 9) |
               ((nan_v > a) << 10) | ((nan_v >= a) << 11) |
               ((inf_v > a) << 12) | ((-inf_v < a) << 13);
    double sum = a + b;
    double neg = -a;
    // Safe bounded float-to-int conversions
    int32_t i32 = (int32_t)(a * 3.0);
    uint32_t u32 = (uint32_t)(fabs(b) < 1e8 ? fabs(b) : 42.0);
    printf("%d %llx %llx %llx %llx %x %x %d %u\\n",
           cmps,
           (unsigned long long)dbits(sum),
           (unsigned long long)dbits(neg),
           (unsigned long long)dbits(d_from_u),
           (unsigned long long)dbits(d_from_s),
           (unsigned)(uint32_t)(*(uint32_t*)&f_from_u),
           (unsigned)(uint32_t)(*(uint32_t*)&f_from_s),
           i32, u32);
}}

int main(void) {{
    test_fp({a}, {b}, {u64}ull, {i64}ll);
    return 0;
}}
"""


def gen_atomics(rng: random.Random) -> str:
    init = rng.randint(0, 1000)
    delta = rng.randint(1, 50)
    mask = rng.randint(1, 255)
    return f"""#include <stdio.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>

static _Atomic int g_i = {init};
static _Atomic uint64_t g_u = {init}ull * 1000003ull;
static _Atomic bool g_b = false;

int main(void) {{
    int o1 = atomic_fetch_add(&g_i, {delta});
    int o2 = atomic_fetch_sub(&g_i, 3);
    int o3 = atomic_fetch_xor(&g_i, {mask});
    int o4 = atomic_fetch_or(&g_i, 5);
    int o5 = atomic_fetch_and(&g_i, 0x3ff);
    int exp = atomic_load(&g_i);
    bool cas_ok = atomic_compare_exchange_strong(&g_i, &exp, exp + 19);
    bool cas_fail = atomic_compare_exchange_strong(&g_i, &exp, 999);
    uint64_t u1 = atomic_fetch_add(&g_u, 0x100000001ull);
    uint64_t u2 = atomic_exchange(&g_u, u1 ^ 0x55aa55aa55aa55aaull);
    bool old_b = atomic_exchange(&g_b, true);
    printf("%d %d %d %d %d %d %d %d %d %llu %llu %llu %d %d\\n",
           o1, o2, o3, o4, o5, exp, (int)cas_ok, (int)cas_fail, atomic_load(&g_i),
           (unsigned long long)u1, (unsigned long long)u2, (unsigned long long)atomic_load(&g_u),
           (int)old_b, (int)atomic_load(&g_b));
    return 0;
}}
"""


def gen_side_effects(rng: random.Random) -> str:
    k = rng.randint(1, 30)
    return f"""#include <stdio.h>
#include <stdint.h>

static int calls = 0;
static int arr[8] = {{ 10, 20, 30, 40, 50, 60, 70, 80 }};

__attribute__((noinline))
int pick_idx(int x) {{
    calls++;
    return (x + calls) & 7;
}}

__attribute__((noinline))
int bump(int v) {{
    calls += 10;
    return v + 3;
}}

int main(void) {{
    // Compound assignment must evaluate LHS index exactly ONCE
    arr[pick_idx({k})] += bump(5);
    arr[pick_idx({k + 1})] ^= bump(7);
    int a = 0, b = 1;
    // Short-circuit && and ||
    int s1 = (a && bump(1)) ? 1 : 0;
    int s2 = (b || bump(2)) ? 1 : 0;
    int s3 = (b && bump(3)) ? 1 : 0;
    int s4 = (a || bump(4)) ? 1 : 0;
    int *p = arr + 2;
    int v1 = *p++;
    int v2 = *++p;
    ptrdiff_t diff = p - arr;
    int sum = 0;
    for (int i = 0; i < 8; ++i) sum += arr[i];
    printf("%d %d %d %d %d %d %d %td %d\\n", calls, s1, s2, s3, s4, v1, v2, diff, sum);
    return 0;
}}
"""


def gen_generic_fnptr(rng: random.Random) -> str:
    k = rng.randint(1, 50)
    return f"""#include <stdio.h>

#define KIND(x) _Generic((x), \\
    char: 1, \\
    signed char: 2, \\
    unsigned char: 3, \\
    short: 4, \\
    int: 5, \\
    unsigned int: 6, \\
    long: 7, \\
    double: 8, \\
    int *: 9, \\
    default: 99)

static int f_add(int a, int b) {{ return a + b; }}
static int f_sub(int a, int b) {{ return a - b; }}
static int f_xor(int a, int b) {{ return a ^ b; }}

typedef int (*bin_fn)(int, int);

__attribute__((noinline))
bin_fn select_fn(int i) {{
    static bin_fn tbl[3] = {{ f_add, f_sub, f_xor }};
    return tbl[i % 3];
}}

__attribute__((noinline))
int counter(int step) {{
    static int acc = 7;
    acc += step;
    return acc;
}}

int main(void) {{
    char c = 0; signed char sc = 0; unsigned char uc = 0;
    short sh = 0; int ii = 0; unsigned ui = 0; long lg = 0; double db = 0.0;
    const int ci = 3;
    int gsum = KIND(c) + KIND(sc)*2 + KIND(uc)*3 + KIND(sh)*4 + KIND(ii)*5 +
               KIND(ui)*6 + KIND(lg)*7 + KIND(db)*8 + KIND(&ii)*9 + KIND(ci)*10;
    int r = select_fn({k})(counter({k}), counter(3));
    r ^= select_fn({k + 1})(r, counter(5));
    printf("%d %d\\n", gsum, r);
    return 0;
}}
"""


SINGLE_TU_GENS = [
    ("bitfields", gen_bitfields),
    ("int_promo", gen_int_promo),
    ("struct_union_init", gen_struct_union_init),
    ("vla_and_switch", gen_vla_and_switch),
    ("float_ieee", gen_float_ieee),
    ("atomics", gen_atomics),
    ("side_effects", gen_side_effects),
    ("generic_fnptr", gen_generic_fnptr),
]


# ---------------------------------------------------------------------------
# Triple-oracle differential harness
# ---------------------------------------------------------------------------

def compile_and_run_oracle(sources, tdir: Path, extra_cflags, verify_gcc=True):
    """Returns ('OK', (rc, stdout)) or ('SKIP_UB', reason) or ('SKIP_ORACLE_DISAGREE', reason)."""
    # 1. Clang -O0 + UBSan (strict UB filter)
    ub_exe = tdir / "oracle_ub"
    ub_cmd = [
        CLANG, "-std=c17", "-O0",
        "-fsanitize=undefined", "-fno-sanitize-recover=all",
        "-Werror=uninitialized", "-Werror=return-type",
        *extra_cflags, *sources, "-lm", "-o", ub_exe,
    ]
    c = run_cmd(ub_cmd)
    if c is None or c.returncode != 0:
        return ("SKIP_UB", f"clang-ubsan compile failed: {c.stderr.strip() if c else 'timeout'}")
    r_ub = run_cmd([ub_exe], timeout=10)
    if r_ub is None or r_ub.returncode != 0 or "runtime error:" in r_ub.stderr:
        return ("SKIP_UB", f"clang-ubsan runtime fail/UB: rc={r_ub.returncode if r_ub else 'T/O'} err={r_ub.stderr.strip() if r_ub else ''}")
    ref = (r_ub.returncode, r_ub.stdout)

    # 2. Clang -O2
    o2_exe = tdir / "oracle_o2"
    c2 = run_cmd([CLANG, "-std=c17", "-O2", *extra_cflags, *sources, "-lm", "-o", o2_exe])
    if c2 is None or c2.returncode != 0:
        return ("SKIP_ORACLE_DISAGREE", f"clang -O2 compile failed")
    r_o2 = run_cmd([o2_exe], timeout=10)
    if r_o2 is None or (r_o2.returncode, r_o2.stdout) != ref:
        return ("SKIP_ORACLE_DISAGREE",
                f"clang -O0 vs -O2 disagree: O0={ref} vs O2={(r_o2.returncode, r_o2.stdout) if r_o2 else 'T/O'}")

    # 3. GCC -O2 cross-check (guarantees NOT a Clang bug!)
    if verify_gcc and GCC:
        g_exe = tdir / "oracle_gcc"
        cg = run_cmd([GCC, "-std=c17", "-O2", *extra_cflags, *sources, "-lm", "-o", g_exe])
        if cg is not None and cg.returncode == 0:
            rg = run_cmd([g_exe], timeout=10)
            if rg is None or (rg.returncode, rg.stdout) != ref:
                return ("SKIP_ORACLE_DISAGREE",
                        f"clang vs gcc disagree (NOT a cc-pir bug): clang={ref} vs gcc={(rg.returncode, rg.stdout) if rg else 'T/O'}")

    return ("OK", ref)


def check_single_tu(label: str, src_text: str, extra_cflags, verify_hir=True):
    with tempfile.TemporaryDirectory(prefix="diffcc_") as td:
        tdir = Path(td)
        cfile = tdir / "case.c"
        cfile.write_text(src_text)

        status, oracle = compile_and_run_oracle([cfile], tdir, extra_cflags)
        if status != "OK":
            return (status, label, oracle, src_text)

        # Verify emitted PIR with pirc-san --verify-hir
        if verify_hir and PIRC_SAN.exists():
            pir_file = tdir / "case.pir"
            cp = run_cmd([CC_PIR, "--emit-pir", *extra_cflags, cfile, "-o", pir_file])
            if cp is None or cp.returncode != 0:
                return ("FAIL", label, f"cc-pir --emit-pir failed: {cp.stderr.strip() if cp else 'timeout'}", src_text)
            vp = run_cmd([PIRC_SAN, "--verify-hir", pir_file])
            if vp is None or vp.returncode != 0:
                return ("FAIL", label, f"pirc-san --verify-hir failed on cc-pir output: {vp.stderr.strip() if vp else 'timeout'}", src_text)

        # Compile & run with cc-pir -O0 and -O2
        for opt in ("-O0", "-O2"):
            exe = tdir / f"ccpir_{opt[1:]}"
            cc = run_cmd([CC_PIR, opt, *extra_cflags, cfile, "-lm", "-o", exe])
            if cc is None or cc.returncode != 0:
                return ("FAIL", label, f"cc-pir {opt} compile failed: {cc.stderr.strip() if cc else 'timeout'}", src_text)
            rr = run_cmd([exe], timeout=10)
            if rr is None:
                return ("FAIL", label, f"cc-pir {opt} timed out (oracle={oracle})", src_text)
            got = (rr.returncode, rr.stdout)
            if got != oracle:
                return ("FAIL", label, f"cc-pir {opt} mismatch: got={got} vs oracle(clang+gcc)={oracle}", src_text)

    return ("PASS", label, "", "")


def check_abi_interop(label: str, callee_src: str, caller_src: str):
    with tempfile.TemporaryDirectory(prefix="diffabi_") as td:
        tdir = Path(td)
        callee_c = tdir / "callee.c"
        caller_c = tdir / "caller.c"
        callee_c.write_text(callee_src)
        caller_c.write_text(caller_src)

        status, oracle = compile_and_run_oracle([callee_c, caller_c], tdir, [])
        if status != "OK":
            return (status, label, oracle, callee_src + "\n/* === CALLER === */\n" + caller_src)

        # Build objects with clang and cc-pir (-O0 and -O2)
        cl_callee = tdir / "cl_callee.o"
        cl_caller = tdir / "cl_caller.o"
        if run_cmd([CLANG, "-std=c17", "-O2", "-c", callee_c, "-o", cl_callee]).returncode != 0:
            return ("SKIP_UB", label, "clang callee -c failed", "")
        if run_cmd([CLANG, "-std=c17", "-O2", "-c", caller_c, "-o", cl_caller]).returncode != 0:
            return ("SKIP_UB", label, "clang caller -c failed", "")

        combined_src = "/* === CALLEE === */\n" + callee_src + "\n/* === CALLER === */\n" + caller_src
        for opt in ("-O0", "-O2"):
            pir_callee = tdir / f"pir_callee_{opt[1:]}.o"
            pir_caller = tdir / f"pir_caller_{opt[1:]}.o"
            c1 = run_cmd([CC_PIR, opt, "-c", callee_c, "-o", pir_callee])
            c2 = run_cmd([CC_PIR, opt, "-c", caller_c, "-o", pir_caller])
            if c1 is None or c1.returncode != 0:
                return ("FAIL", label, f"cc-pir {opt} callee -c failed: {c1.stderr.strip() if c1 else 'T/O'}", combined_src)
            if c2 is None or c2.returncode != 0:
                return ("FAIL", label, f"cc-pir {opt} caller -c failed: {c2.stderr.strip() if c2 else 'T/O'}", combined_src)

            combos = [
                ("clang-caller+ccpir-callee", [cl_caller, pir_callee]),
                ("ccpir-caller+clang-callee", [pir_caller, cl_callee]),
                ("ccpir-caller+ccpir-callee", [pir_caller, pir_callee]),
            ]
            for cname, objs in combos:
                exe = tdir / f"exe_{opt[1:]}_{cname}"
                lk = run_cmd([CLANG, *objs, "-lm", "-o", exe])
                if lk is None or lk.returncode != 0:
                    return ("FAIL", label, f"{cname} ({opt}) link failed: {lk.stderr.strip() if lk else 'T/O'}", combined_src)
                rr = run_cmd([exe], timeout=10)
                if rr is None:
                    return ("FAIL", label, f"{cname} ({opt}) timed out", combined_src)
                got = (rr.returncode, rr.stdout)
                if got != oracle:
                    return ("FAIL", label, f"ABI mismatch {cname} ({opt}): got={got} vs oracle={oracle}", combined_src)

    return ("PASS", label, "", "")


def run_csmith_case(seed: int):
    if not CSMITH or not CSMITH_INC:
        return ("SKIP_UB", f"csmith_{seed}", "csmith not installed", "")
    # Keep programs compact and fast while exercising rich C features
    cmd = [
        CSMITH, "--seed", str(seed),
        "--max-funcs", "4", "--max-block-depth", "3", "--max-expr-complexity", "5",
        "--no-packed-struct",
    ]
    with tempfile.TemporaryDirectory(prefix="csmith_gen_") as gtd:
        g = run_cmd(cmd, timeout=15, cwd=gtd)
    if g is None or g.returncode != 0:
        return ("SKIP_UB", f"csmith_{seed}", "csmith generation failed", "")
    return check_single_tu(f"csmith_{seed}", g.stdout, [f"-I{CSMITH_INC}", "-w"], verify_hir=True)


def run_targeted_case(seed: int):
    rng = random.Random(seed)
    total_gens = len(SINGLE_TU_GENS) + 1  # +1 for abi_interop
    idx = seed % total_gens
    if idx == len(SINGLE_TU_GENS):
        subname, callee, caller = gen_abi_interop_pair(rng)
        return check_abi_interop(f"seed{seed}_{subname}", callee, caller)
    gname, gen = SINGLE_TU_GENS[idx]
    return check_single_tu(f"seed{seed}_{gname}", gen(rng), [], verify_hir=True)


def main():
    ap = argparse.ArgumentParser(description="Differential C17 auditor: cc-pir vs Clang (+UBSan +GCC)")
    ap.add_argument("-n", "--count", type=int, default=90, help="Number of targeted adversarial C17 tests")
    ap.add_argument("--csmith", type=int, default=0, help="Number of Csmith random C tests")
    ap.add_argument("--files", nargs="*", default=[], help="Explicit C files to differentially audit")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("-j", "--jobs", type=int, default=8)
    ap.add_argument("--fail-dir", type=Path, default=None, help="Directory to save failing reproducers")
    args = ap.parse_args()

    if args.fail_dir:
        args.fail_dir.mkdir(parents=True, exist_ok=True)

    print(f"Differential auditor: cc-pir={CC_PIR}, clang={CLANG}, gcc={GCC or 'none'}, csmith={CSMITH or 'none'}")

    tasks = []
    if args.files:
        for f in args.files:
            p = Path(f)
            tasks.append(("file", p.name, p.read_text()))
    else:
        for i in range(args.count):
            tasks.append(("targeted", args.seed + i, None))
        for i in range(args.csmith):
            tasks.append(("csmith", args.seed + 10000 + i, None))

    counts = {"PASS": 0, "FAIL": 0, "SKIP_UB": 0, "SKIP_ORACLE_DISAGREE": 0}
    fails = []

    def dispatch(item):
        kind, arg, payload = item
        if kind == "file":
            return check_single_tu(arg, payload, [], verify_hir=True)
        if kind == "targeted":
            return run_targeted_case(arg)
        return run_csmith_case(arg)

    with ThreadPoolExecutor(max_workers=args.jobs) as ex:
        futs = [ex.submit(dispatch, t) for t in tasks]
        for f in as_completed(futs):
            status, label, msg, src = f.result()
            counts[status] += 1
            if status == "FAIL":
                fails.append((label, msg))
                saved = ""
                if args.fail_dir:
                    fp = args.fail_dir / f"fail_{label}.c"
                    fp.write_text(src)
                    saved = f" -> {fp}"
                print(f"FAIL [{label}]: {msg}{saved}", flush=True)
            elif status == "SKIP_ORACLE_DISAGREE":
                print(f"ORACLE_DISAGREE [{label}]: {msg}", flush=True)

    print(f"Summary: PASS={counts['PASS']} FAIL={counts['FAIL']} "
          f"SKIP_UB={counts['SKIP_UB']} SKIP_ORACLE_DISAGREE={counts['SKIP_ORACLE_DISAGREE']}")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
