/*
 * Minimal PE/COFF x86-64 in-memory loader & live executor for pirc Win64 testing.
 * Loads one or more COFF x86-64 .obj files (from pirc and/or clang --target=x86_64-pc-windows-msvc),
 * resolves COFF relocations, synthesizes 12-byte abs-jump PLT stubs inside the same mmap arena
 * for Win64-ABI (__attribute__((ms_abi))) host runtime shims, and invokes main() via ms_abi.
 */
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* ---- COFF x86-64 structures (packed via little-endian byte readers) ---- */
static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}
static int32_t rds32(const uint8_t *p) { return (int32_t)rd32(p); }
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32u);
}
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}
static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr32(p + 4, (uint32_t)(v >> 32u));
}

#define IMAGE_FILE_MACHINE_AMD64 0x8664u
#define IMAGE_SCN_CNT_UNINITIALIZED_DATA 0x00000080u
#define IMAGE_REL_AMD64_ABSOLUTE 0x0000u
#define IMAGE_REL_AMD64_ADDR64   0x0001u
#define IMAGE_REL_AMD64_ADDR32   0x0002u
#define IMAGE_REL_AMD64_ADDR32NB 0x0003u
#define IMAGE_REL_AMD64_REL32    0x0004u
#define IMAGE_REL_AMD64_REL32_1  0x0005u
#define IMAGE_REL_AMD64_REL32_2  0x0006u
#define IMAGE_REL_AMD64_REL32_3  0x0007u
#define IMAGE_REL_AMD64_REL32_4  0x0008u
#define IMAGE_REL_AMD64_REL32_5  0x0009u
#define IMAGE_REL_AMD64_SECTION  0x000Au
#define IMAGE_REL_AMD64_SECREL   0x000Bu

/* ---- Win64 ms_abi runtime shims ---- */
static void *__attribute__((ms_abi)) w_malloc(size_t n) { return malloc(n); }
static void *__attribute__((ms_abi)) w_calloc(size_t n, size_t s) { return calloc(n, s); }
static void *__attribute__((ms_abi)) w_realloc(void *p, size_t n) { return realloc(p, n); }
static void __attribute__((ms_abi)) w_free(void *p) { free(p); }
static void *__attribute__((ms_abi)) w_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static void *__attribute__((ms_abi)) w_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
static void *__attribute__((ms_abi)) w_memset(void *d, int c, size_t n) { return memset(d, c, n); }
static int __attribute__((ms_abi)) w_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
static size_t __attribute__((ms_abi)) w_strlen(const char *s) { return strlen(s); }
static int __attribute__((ms_abi)) w_strcmp(const char *a, const char *b) { return strcmp(a, b); }
static int __attribute__((ms_abi)) w_strncmp(const char *a, const char *b, size_t n) { return strncmp(a, b, n); }
static int __attribute__((ms_abi)) w_putchar(int c) { return putchar(c); }
static int __attribute__((ms_abi)) w_puts(const char *s) { return puts(s); }
static void __attribute__((ms_abi)) w_abort(void) { abort(); }
static void __attribute__((ms_abi)) w_exit(int c) { exit(c); }
static double __attribute__((ms_abi)) w_sin(double x) { return sin(x); }
static double __attribute__((ms_abi)) w_cos(double x) { return cos(x); }
static double __attribute__((ms_abi)) w_sqrt(double x) { return sqrt(x); }
static float __attribute__((ms_abi)) w_sqrtf(float x) { return sqrtf(x); }
static double __attribute__((ms_abi)) w_fabs(double x) { return fabs(x); }
static float __attribute__((ms_abi)) w_fabsf(float x) { return fabsf(x); }
static double __attribute__((ms_abi)) w_floor(double x) { return floor(x); }
static float __attribute__((ms_abi)) w_floorf(float x) { return floorf(x); }
static double __attribute__((ms_abi)) w_ceil(double x) { return ceil(x); }
static float __attribute__((ms_abi)) w_ceilf(float x) { return ceilf(x); }
static double __attribute__((ms_abi)) w_trunc(double x) { return trunc(x); }
static float __attribute__((ms_abi)) w_truncf(float x) { return truncf(x); }
static double __attribute__((ms_abi)) w_round(double x) { return round(x); }
static float __attribute__((ms_abi)) w_roundf(float x) { return roundf(x); }
static double __attribute__((ms_abi)) w_fma(double a, double b, double c) { return fma(a, b, c); }
static float __attribute__((ms_abi)) w_fmaf(float a, float b, float c) { return fmaf(a, b, c); }
static double __attribute__((ms_abi)) w_fmin(double a, double b) { return fmin(a, b); }
static float __attribute__((ms_abi)) w_fminf(float a, float b) { return fminf(a, b); }
static double __attribute__((ms_abi)) w_fmax(double a, double b) { return fmax(a, b); }
static float __attribute__((ms_abi)) w_fmaxf(float a, float b) { return fmaxf(a, b); }
static double __attribute__((ms_abi)) w_fmod(double x, double y) { return fmod(x, y); }
static float __attribute__((ms_abi)) w_fmodf(float x, float y) { return fmodf(x, y); }
static double __attribute__((ms_abi)) w_pow(double x, double y) { return pow(x, y); }

static void __attribute__((ms_abi)) w_atomic_load_16(const void *ptr, void *out, int32_t order) {
    (void)order; memcpy(out, ptr, 16u);
}
static void __attribute__((ms_abi)) w_atomic_store_16(void *ptr, const void *val, int32_t order) {
    (void)order; memcpy(ptr, val, 16u);
}
static void __attribute__((ms_abi)) w_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order) {
    (void)order;
    uint64_t o[2], v[2], n[2];
    memcpy(o, ptr, 16u); memcpy(v, val, 16u); memcpy(out, o, 16u);
    n[0] = o[0]; n[1] = o[1];
    if (op == 0)      { n[0] = o[0] + v[0]; n[1] = o[1] + v[1] + (n[0] < o[0] ? 1u : 0u); }
    else if (op == 1) { n[0] = o[0] - v[0]; n[1] = o[1] - v[1] - (o[0] < v[0] ? 1u : 0u); }
    else if (op == 2) { n[0] = o[0] & v[0]; n[1] = o[1] & v[1]; }
    else if (op == 3) { n[0] = o[0] | v[0]; n[1] = o[1] | v[1]; }
    else if (op == 4) { n[0] = o[0] ^ v[0]; n[1] = o[1] ^ v[1]; }
    else if (op == 5) { n[0] = v[0];        n[1] = v[1];        }
    memcpy(ptr, n, 16u);
}
static uint8_t __attribute__((ms_abi)) w_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out, int32_t s, int32_t f) {
    (void)s; (void)f;
    uint8_t cur[16];
    memcpy(cur, ptr, 16u); memcpy(out, cur, 16u);
    uint8_t ok = (memcmp(cur, exp, 16u) == 0) ? 1u : 0u;
    if (ok) memcpy(ptr, des, 16u);
    return ok;
}

/* Minimal Win64 ms_abi printf supporting %d,%i,%u,%ld,%lu,%lld,%llu,%x,%X,%p,%s,%c,%f,%g,%% */
static int __attribute__((ms_abi)) w_printf(const char *fmt, ...) {
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int total = 0;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') { putchar(*p); total++; continue; }
        p++;
        char spec[32];
        size_t sl = 0u;
        spec[sl++] = '%';
        while (*p && strchr("-+ #0123456789.*", *p) && sl + 4u < sizeof(spec)) {
            spec[sl++] = *p++;
        }
        int is_long = 0;
        while (*p == 'l') { is_long++; p++; }
        if (*p == 'z') { is_long = 2; p++; }
        char c = *p;
        if (c == '\0') break;
        if (c == '%') { putchar('%'); total++; continue; }
        if (c == 'd' || c == 'i') {
            if (is_long >= 2) {
                spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = c; spec[sl] = '\0';
                total += printf(spec, __builtin_va_arg(ap, long long));
            } else {
                spec[sl++] = c; spec[sl] = '\0';
                total += printf(spec, __builtin_va_arg(ap, int));
            }
        } else if (c == 'u' || c == 'x' || c == 'X' || c == 'o') {
            if (is_long >= 2) {
                spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = c; spec[sl] = '\0';
                total += printf(spec, __builtin_va_arg(ap, unsigned long long));
            } else {
                spec[sl++] = c; spec[sl] = '\0';
                total += printf(spec, __builtin_va_arg(ap, unsigned int));
            }
        } else if (c == 'f' || c == 'F' || c == 'e' || c == 'E' || c == 'g' || c == 'G') {
            spec[sl++] = c; spec[sl] = '\0';
            total += printf(spec, __builtin_va_arg(ap, double));
        } else if (c == 's') {
            spec[sl++] = 's'; spec[sl] = '\0';
            total += printf(spec, __builtin_va_arg(ap, const char *));
        } else if (c == 'p') {
            spec[sl++] = 'p'; spec[sl] = '\0';
            total += printf(spec, __builtin_va_arg(ap, void *));
        } else if (c == 'c') {
            spec[sl++] = 'c'; spec[sl] = '\0';
            total += printf(spec, __builtin_va_arg(ap, int));
        }
    }
    __builtin_ms_va_end(ap);
    return total;
}

/* 5-arg PIR i128 div/mod libcalls for Win64 */
static void __attribute__((ms_abi)) w_udivti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    unsigned __int128 a = ((unsigned __int128)ahi << 64u) | alo;
    unsigned __int128 b = ((unsigned __int128)bhi << 64u) | blo;
    unsigned __int128 q = a / b;
    out[0] = (uint64_t)q;
    out[1] = (uint64_t)(q >> 64u);
}
static void __attribute__((ms_abi)) w_divti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    __int128 a = (__int128)(((unsigned __int128)ahi << 64u) | alo);
    __int128 b = (__int128)(((unsigned __int128)bhi << 64u) | blo);
    __int128 q = a / b;
    out[0] = (uint64_t)(unsigned __int128)q;
    out[1] = (uint64_t)((unsigned __int128)q >> 64u);
}
static void __attribute__((ms_abi)) w_umodti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    unsigned __int128 a = ((unsigned __int128)ahi << 64u) | alo;
    unsigned __int128 b = ((unsigned __int128)bhi << 64u) | blo;
    unsigned __int128 r = a % b;
    out[0] = (uint64_t)r;
    out[1] = (uint64_t)(r >> 64u);
}
static void __attribute__((ms_abi)) w_modti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    __int128 a = (__int128)(((unsigned __int128)ahi << 64u) | alo);
    __int128 b = (__int128)(((unsigned __int128)bhi << 64u) | blo);
    __int128 r = a % b;
    out[0] = (uint64_t)(unsigned __int128)r;
    out[1] = (uint64_t)((unsigned __int128)r >> 64u);
}

/* Win64 __chkstk / ___chkstk_ms: probes stack pages down by %rax bytes, preserves %rax and all regs. */
static void __attribute__((naked)) w_chkstk(void) {
    __asm__ volatile(
        "pushq %%rcx\n"
        "pushq %%rax\n"
        "cmpq $0x1000, %%rax\n"
        "leaq 24(%%rsp), %%rcx\n"
        "jb 2f\n"
        "1:\n"
        "subq $0x1000, %%rcx\n"
        "orq $0, (%%rcx)\n"
        "subq $0x1000, %%rax\n"
        "cmpq $0x1000, %%rax\n"
        "ja 1b\n"
        "2:\n"
        "subq %%rax, %%rcx\n"
        "orq $0, (%%rcx)\n"
        "popq %%rax\n"
        "popq %%rcx\n"
        "retq\n"
        :::
    );
}

/* Win64 setjmp/longjmp saving rbx,rbp,rsi,rdi,r12..r15,rsp,rip,xmm6..xmm15 into 256B buf (rcx). */
static void __attribute__((naked)) w_setjmp(void) {
    __asm__ volatile(
        "movq %%rbx, 0(%%rcx)\n"
        "movq %%rbp, 8(%%rcx)\n"
        "movq %%rsi, 16(%%rcx)\n"
        "movq %%rdi, 24(%%rcx)\n"
        "movq %%r12, 32(%%rcx)\n"
        "movq %%r13, 40(%%rcx)\n"
        "movq %%r14, 48(%%rcx)\n"
        "movq %%r15, 56(%%rcx)\n"
        "leaq 8(%%rsp), %%rax\n"
        "movq %%rax, 64(%%rcx)\n"
        "movq (%%rsp), %%rax\n"
        "movq %%rax, 72(%%rcx)\n"
        "movdqu %%xmm6,  80(%%rcx)\n"
        "movdqu %%xmm7,  96(%%rcx)\n"
        "movdqu %%xmm8,  112(%%rcx)\n"
        "movdqu %%xmm9,  128(%%rcx)\n"
        "movdqu %%xmm10, 144(%%rcx)\n"
        "movdqu %%xmm11, 160(%%rcx)\n"
        "movdqu %%xmm12, 176(%%rcx)\n"
        "movdqu %%xmm13, 192(%%rcx)\n"
        "movdqu %%xmm14, 208(%%rcx)\n"
        "movdqu %%xmm15, 224(%%rcx)\n"
        "xorl %%eax, %%eax\n"
        "retq\n"
        :::
    );
}

static void __attribute__((naked)) w_longjmp(void) {
    __asm__ volatile(
        "movl %%edx, %%eax\n"
        "testl %%eax, %%eax\n"
        "jnz 1f\n"
        "movl $1, %%eax\n"
        "1:\n"
        "movq 0(%%rcx), %%rbx\n"
        "movq 8(%%rcx), %%rbp\n"
        "movq 16(%%rcx), %%rsi\n"
        "movq 24(%%rcx), %%rdi\n"
        "movq 32(%%rcx), %%r12\n"
        "movq 40(%%rcx), %%r13\n"
        "movq 48(%%rcx), %%r14\n"
        "movq 56(%%rcx), %%r15\n"
        "movdqu 80(%%rcx),  %%xmm6\n"
        "movdqu 96(%%rcx),  %%xmm7\n"
        "movdqu 112(%%rcx), %%xmm8\n"
        "movdqu 128(%%rcx), %%xmm9\n"
        "movdqu 144(%%rcx), %%xmm10\n"
        "movdqu 160(%%rcx), %%xmm11\n"
        "movdqu 176(%%rcx), %%xmm12\n"
        "movdqu 192(%%rcx), %%xmm13\n"
        "movdqu 208(%%rcx), %%xmm14\n"
        "movdqu 224(%%rcx), %%xmm15\n"
        "movq 64(%%rcx), %%rsp\n"
        "jmpq *72(%%rcx)\n"
        :::
    );
}

static uint32_t g_tls_index = 0u;
static int g_fltused = 1;

typedef struct { const char *name; void *addr; bool is_func; } HostShim;
static const HostShim HOST_SHIMS[] = {
    { "malloc", (void *)w_malloc, true },
    { "calloc", (void *)w_calloc, true },
    { "realloc", (void *)w_realloc, true },
    { "free", (void *)w_free, true },
    { "memcpy", (void *)w_memcpy, true },
    { "memmove", (void *)w_memmove, true },
    { "memset", (void *)w_memset, true },
    { "memcmp", (void *)w_memcmp, true },
    { "strlen", (void *)w_strlen, true },
    { "strcmp", (void *)w_strcmp, true },
    { "strncmp", (void *)w_strncmp, true },
    { "putchar", (void *)w_putchar, true },
    { "puts", (void *)w_puts, true },
    { "printf", (void *)w_printf, true },
    { "abort", (void *)w_abort, true },
    { "exit", (void *)w_exit, true },
    { "sin", (void *)w_sin, true },
    { "cos", (void *)w_cos, true },
    { "sqrt", (void *)w_sqrt, true },
    { "sqrtf", (void *)w_sqrtf, true },
    { "fabs", (void *)w_fabs, true },
    { "fabsf", (void *)w_fabsf, true },
    { "floor", (void *)w_floor, true },
    { "floorf", (void *)w_floorf, true },
    { "ceil", (void *)w_ceil, true },
    { "ceilf", (void *)w_ceilf, true },
    { "trunc", (void *)w_trunc, true },
    { "truncf", (void *)w_truncf, true },
    { "round", (void *)w_round, true },
    { "roundf", (void *)w_roundf, true },
    { "fma", (void *)w_fma, true },
    { "fmaf", (void *)w_fmaf, true },
    { "fmin", (void *)w_fmin, true },
    { "fminf", (void *)w_fminf, true },
    { "fmax", (void *)w_fmax, true },
    { "fmaxf", (void *)w_fmaxf, true },
    { "fmod", (void *)w_fmod, true },
    { "fmodf", (void *)w_fmodf, true },
    { "pow", (void *)w_pow, true },
    { "__pir_divti3", (void *)w_divti3, true },
    { "__pir_udivti3", (void *)w_udivti3, true },
    { "__pir_modti3", (void *)w_modti3, true },
    { "__pir_umodti3", (void *)w_umodti3, true },
    { "__pir_atomic_load_16", (void *)w_atomic_load_16, true },
    { "__pir_atomic_store_16", (void *)w_atomic_store_16, true },
    { "__pir_atomic_rmw_16", (void *)w_atomic_rmw_16, true },
    { "__pir_atomic_cmpxchg_16", (void *)w_atomic_cmpxchg_16, true },
    { "__chkstk", (void *)w_chkstk, true },
    { "___chkstk_ms", (void *)w_chkstk, true },
    { "__pir_setjmp", (void *)w_setjmp, true },
    { "__pir_longjmp", (void *)w_longjmp, true },
    { "setjmp", (void *)w_setjmp, true },
    { "longjmp", (void *)w_longjmp, true },
    { "_tls_index", (void *)&g_tls_index, false },
    { "_fltused", (void *)&g_fltused, false },
    { NULL, NULL, false }
};

typedef struct {
    uint8_t *raw;
    size_t   raw_len;
    uint16_t nsec;
    uint32_t sym_off;
    uint32_t nsym;
    uint32_t str_off;
    uint8_t **sec_mem;
    uint32_t *sec_size;
    uint32_t *sec_rel_off;
    uint32_t *sec_nrel;
} CoffObj;

typedef struct {
    char    *name;
    uint8_t *addr;
    bool     is_weak;
} GlobalSym;

static void get_sym_name(const CoffObj *o, const uint8_t *se, char *buf, size_t cap) {
    if (rd32(se) == 0u) {
        uint32_t off = rd32(se + 4);
        const char *s = (const char *)(o->raw + o->str_off + off);
        snprintf(buf, cap, "%s", s);
    } else {
        size_t n = 0u;
        while (n < 8u && se[n] != 0u && n + 1u < cap) {
            buf[n] = (char)se[n];
            n++;
        }
        buf[n] = '\0';
    }
}

static uint8_t *arena_alloc(uint8_t *arena, size_t *pos, size_t cap, size_t sz, size_t align) {
    size_t p = (*pos + align - 1u) & ~(align - 1u);
    if (p + sz > cap) {
        fprintf(stderr, "win64_coff_run: arena overflow\n");
        exit(2);
    }
    *pos = p + sz;
    return arena + p;
}

static uint8_t *make_trampoline(uint8_t *arena, size_t *pos, size_t cap, void *target) {
    uint8_t *p = arena_alloc(arena, pos, cap, 16u, 16u);
    /* jmp qword ptr [rip + 0]; .quad target  (preserves ALL registers including rax for __chkstk!) */
    p[0] = 0xFFu; p[1] = 0x25u;
    p[2] = 0x00u; p[3] = 0x00u; p[4] = 0x00u; p[5] = 0x00u;
    wr64(p + 6, (uint64_t)(uintptr_t)target);
    return p;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: win64_coff_run <obj1.obj> [obj2.obj ...]\n");
        return 2;
    }

    int nobjs = argc - 1;
    CoffObj *objs = (CoffObj *)calloc((size_t)nobjs, sizeof(CoffObj));
    if (!objs) return 2;

    size_t arena_cap = 32u * 1024u * 1024u;
    uint8_t *arena = (uint8_t *)mmap(NULL, arena_cap, PROT_READ | PROT_WRITE | PROT_EXEC,
                                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (arena == MAP_FAILED) { perror("mmap"); return 2; }
    size_t arena_pos = 0u;

    GlobalSym *gsyms = NULL;
    size_t ngsyms = 0u, gcap = 0u;

    /* Pre-populate host shims (trampolines inside arena so REL32 always fits!) */
    for (size_t i = 0u; HOST_SHIMS[i].name != NULL; ++i) {
        if (ngsyms == gcap) {
            gcap = gcap ? gcap * 2u : 256u;
            gsyms = (GlobalSym *)realloc(gsyms, gcap * sizeof(GlobalSym));
        }
        gsyms[ngsyms].name = strdup(HOST_SHIMS[i].name);
        if (HOST_SHIMS[i].is_func) {
            gsyms[ngsyms].addr = make_trampoline(arena, &arena_pos, arena_cap, HOST_SHIMS[i].addr);
        } else {
            uint8_t *slot = arena_alloc(arena, &arena_pos, arena_cap, 8u, 8u);
            memset(slot, 0, 8u);
            gsyms[ngsyms].addr = slot;
        }
        gsyms[ngsyms].is_weak = true;
        ngsyms++;
    }

    /* 1. Load all COFF objects & allocate their sections in arena. */
    for (int oi = 0; oi < nobjs; ++oi) {
        FILE *f = fopen(argv[oi + 1], "rb");
        if (!f) { perror(argv[oi + 1]); return 2; }
        fseek(f, 0, SEEK_END);
        long flen = ftell(f);
        fseek(f, 0, SEEK_SET);
        CoffObj *o = &objs[oi];
        o->raw_len = (size_t)flen;
        o->raw = (uint8_t *)malloc(o->raw_len);
        if (!o->raw || fread(o->raw, 1u, o->raw_len, f) != o->raw_len) {
            fprintf(stderr, "win64_coff_run: failed reading %s\n", argv[oi + 1]);
            return 2;
        }
        fclose(f);

        uint16_t machine = rd16(o->raw);
        if (machine != IMAGE_FILE_MACHINE_AMD64) {
            fprintf(stderr, "win64_coff_run: %s is not AMD64 COFF (0x%x)\n", argv[oi + 1], machine);
            return 2;
        }
        o->nsec    = rd16(o->raw + 2);
        o->sym_off = rd32(o->raw + 8);
        o->nsym    = rd32(o->raw + 12);
        uint16_t opt_sz = rd16(o->raw + 16);
        o->str_off = o->sym_off + o->nsym * 18u;

        o->sec_mem     = (uint8_t **)calloc(o->nsec, sizeof(uint8_t *));
        o->sec_size    = (uint32_t *)calloc(o->nsec, sizeof(uint32_t));
        o->sec_rel_off = (uint32_t *)calloc(o->nsec, sizeof(uint32_t));
        o->sec_nrel    = (uint32_t *)calloc(o->nsec, sizeof(uint32_t));

        size_t sh_base = 20u + (size_t)opt_sz;
        for (uint16_t s = 0u; s < o->nsec; ++s) {
            const uint8_t *sh = o->raw + sh_base + (size_t)s * 40u;
            uint32_t raw_sz  = rd32(sh + 16);
            uint32_t raw_ptr = rd32(sh + 20);
            uint32_t rel_ptr = rd32(sh + 24);
            uint16_t nrel    = rd16(sh + 32);
            uint32_t chars   = rd32(sh + 36);
            uint32_t align_bits = (chars >> 20u) & 0xFu;
            size_t al = (align_bits > 0u) ? ((size_t)1u << (align_bits - 1u)) : 16u;
            if (al < 16u) al = 16u;
            if (al > 4096u) al = 4096u;
            size_t alloc_sz = raw_sz > 0u ? (size_t)raw_sz : 16u;
            uint8_t *mem = arena_alloc(arena, &arena_pos, arena_cap, alloc_sz, al);
            if ((chars & IMAGE_SCN_CNT_UNINITIALIZED_DATA) != 0u || raw_ptr == 0u) {
                memset(mem, 0, alloc_sz);
            } else {
                memcpy(mem, o->raw + raw_ptr, raw_sz);
            }
            o->sec_mem[s]     = mem;
            o->sec_size[s]    = raw_sz;
            o->sec_rel_off[s] = rel_ptr;
            o->sec_nrel[s]    = nrel;
            /* Extended relocations count (IMAGE_SCN_LNK_NRELOC_OVFL = 0x01000000) */
            if ((chars & 0x01000000u) != 0u && nrel == 0xFFFFu && rel_ptr != 0u) {
                o->sec_nrel[s]    = rd32(o->raw + rel_ptr) - 1u;
                o->sec_rel_off[s] = rel_ptr + 10u;
            }
        }

        /* Register defined external symbols */
        for (uint32_t si = 0u; si < o->nsym; ++si) {
            const uint8_t *se = o->raw + o->sym_off + (size_t)si * 18u;
            uint32_t val   = rd32(se + 8);
            int16_t  secno = (int16_t)rd16(se + 12);
            uint8_t  scls  = se[16];
            uint8_t  naux  = se[17];
            if (scls == 2u && secno > 0 && (uint16_t)(secno - 1) < o->nsec) {
                char sname[256];
                get_sym_name(o, se, sname, sizeof(sname));
                uint8_t *addr = o->sec_mem[secno - 1] + val;
                bool found = false;
                for (size_t g = 0u; g < ngsyms; ++g) {
                    if (strcmp(gsyms[g].name, sname) == 0) {
                        if (gsyms[g].is_weak) {
                            gsyms[g].addr = addr;
                            gsyms[g].is_weak = false;
                        }
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    if (ngsyms == gcap) {
                        gcap = gcap ? gcap * 2u : 256u;
                        gsyms = (GlobalSym *)realloc(gsyms, gcap * sizeof(GlobalSym));
                    }
                    gsyms[ngsyms].name    = strdup(sname);
                    gsyms[ngsyms].addr    = addr;
                    gsyms[ngsyms].is_weak = false;
                    ngsyms++;
                }
            }
            si += naux;
        }
    }

    /* 2. Apply COFF relocations across all objects. */
    for (int oi = 0; oi < nobjs; ++oi) {
        CoffObj *o = &objs[oi];
        for (uint16_t s = 0u; s < o->nsec; ++s) {
            if (o->sec_nrel[s] == 0u) continue;
            for (uint32_t ri = 0u; ri < o->sec_nrel[s]; ++ri) {
                const uint8_t *re = o->raw + o->sec_rel_off[s] + (size_t)ri * 10u;
                uint32_t vaddr = rd32(re);
                uint32_t symi  = rd32(re + 4);
                uint16_t rtype = rd16(re + 8);
                if (rtype == IMAGE_REL_AMD64_ABSOLUTE) continue;

                const uint8_t *se = o->raw + o->sym_off + (size_t)symi * 18u;
                uint32_t sval  = rd32(se + 8);
                int16_t  secno = (int16_t)rd16(se + 12);
                uint8_t  scls  = se[16];
                uint8_t *target = NULL;
                uint32_t secrel_off = 0u;

                if (secno > 0 && (uint16_t)(secno - 1) < o->nsec) {
                    target = o->sec_mem[secno - 1] + sval;
                    secrel_off = sval;
                } else {
                    char sname[256];
                    get_sym_name(o, se, sname, sizeof(sname));
                    for (size_t g = 0u; g < ngsyms; ++g) {
                        if (strcmp(gsyms[g].name, sname) == 0) {
                            target = gsyms[g].addr;
                            break;
                        }
                    }
                    /* COFF weak external (scls == 105): follow aux symbol TagIndex default! */
                    if (!target && scls == 105u && se[17] >= 1u && symi + 1u < o->nsym) {
                        const uint8_t *aux = o->raw + o->sym_off + (size_t)(symi + 1u) * 18u;
                        uint32_t tag_idx = rd32(aux);
                        if (tag_idx < o->nsym) {
                            const uint8_t *dse = o->raw + o->sym_off + (size_t)tag_idx * 18u;
                            int16_t dsec = (int16_t)rd16(dse + 12);
                            uint32_t dval = rd32(dse + 8);
                            if (dsec > 0 && (uint16_t)(dsec - 1) < o->nsec) {
                                target = o->sec_mem[dsec - 1] + dval;
                            }
                        }
                    }
                    if (!target && scls != 105u) {
                        fprintf(stderr, "win64_coff_run: unresolved symbol '%s'\n", sname);
                        return 2;
                    }
                }

                uint8_t *loc = o->sec_mem[s] + vaddr;
                switch (rtype) {
                    case IMAGE_REL_AMD64_ADDR64: {
                        uint64_t addend = rd64(loc);
                        wr64(loc, (uint64_t)(uintptr_t)target + addend);
                        break;
                    }
                    case IMAGE_REL_AMD64_ADDR32:
                    case IMAGE_REL_AMD64_ADDR32NB: {
                        int32_t addend = rds32(loc);
                        int64_t val = (int64_t)((uintptr_t)target - (uintptr_t)arena) + (int64_t)addend;
                        wr32(loc, (uint32_t)val);
                        break;
                    }
                    case IMAGE_REL_AMD64_REL32:
                    case IMAGE_REL_AMD64_REL32_1:
                    case IMAGE_REL_AMD64_REL32_2:
                    case IMAGE_REL_AMD64_REL32_3:
                    case IMAGE_REL_AMD64_REL32_4:
                    case IMAGE_REL_AMD64_REL32_5: {
                        int64_t extra = (int64_t)(rtype - IMAGE_REL_AMD64_REL32);
                        int32_t addend = rds32(loc);
                        int64_t disp = (int64_t)((intptr_t)target - (intptr_t)(loc + 4 + extra)) + (int64_t)addend;
                        if (disp < INT32_MIN || disp > INT32_MAX) {
                            fprintf(stderr, "win64_coff_run: REL32 overflow (%" PRId64 ")\n", disp);
                            return 2;
                        }
                        wr32(loc, (uint32_t)(int32_t)disp);
                        break;
                    }
                    case IMAGE_REL_AMD64_SECTION: {
                        wr16(loc, (uint16_t)(secno > 0 ? secno : 1));
                        break;
                    }
                    case IMAGE_REL_AMD64_SECREL: {
                        uint32_t addend = rd32(loc);
                        wr32(loc, secrel_off + addend);
                        break;
                    }
                    default:
                        fprintf(stderr, "win64_coff_run: unsupported reloc type 0x%x\n", rtype);
                        return 2;
                }
            }
        }
    }

    /* 3. Find main() and execute via Win64 ms_abi! */
    uint8_t *main_addr = NULL;
    for (size_t g = 0u; g < ngsyms; ++g) {
        if (strcmp(gsyms[g].name, "main") == 0 && !gsyms[g].is_weak) {
            main_addr = gsyms[g].addr;
            break;
        }
    }
    if (!main_addr) {
        fprintf(stderr, "win64_coff_run: symbol 'main' not found\n");
        return 2;
    }

    typedef int (__attribute__((ms_abi)) *WinMainFn)(void);
    WinMainFn fn = (WinMainFn)(uintptr_t)main_addr;
    int rc = fn();
    fflush(stdout);
    return rc;
}
