/*
 * Minimal PE/COFF ARM64 in-memory loader & live executor for pirc Win64 ARM64 testing
 * on Apple Silicon (macOS arm64) hosts using MAP_JIT.
 */
#include <inttypes.h>
#include <libkern/OSCacheControl.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}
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

#define IMAGE_FILE_MACHINE_ARM64 0xAA64u
#define IMAGE_SCN_CNT_UNINITIALIZED_DATA 0x00000080u

#define IMAGE_REL_ARM64_ABSOLUTE       0x0000u
#define IMAGE_REL_ARM64_ADDR32         0x0001u
#define IMAGE_REL_ARM64_ADDR32NB       0x0002u
#define IMAGE_REL_ARM64_BRANCH26       0x0003u
#define IMAGE_REL_ARM64_PAGEBASE_REL21 0x0004u
#define IMAGE_REL_ARM64_REL21          0x0005u
#define IMAGE_REL_ARM64_PAGEOFFSET_12A 0x0006u
#define IMAGE_REL_ARM64_PAGEOFFSET_12L 0x0007u
#define IMAGE_REL_ARM64_SECREL         0x0008u
#define IMAGE_REL_ARM64_SECREL_LOW12A  0x0009u
#define IMAGE_REL_ARM64_SECREL_HIGH12A 0x000Au
#define IMAGE_REL_ARM64_SECREL_LOW12L  0x000Bu
#define IMAGE_REL_ARM64_SECTION        0x000Du
#define IMAGE_REL_ARM64_ADDR64         0x000Eu

/* ARM64 Win64 __chkstk: x15 = bytes/16, touches pages down using x16/x17, preserves all other regs. */
static void __attribute__((naked)) w_a64_chkstk(void) {
    __asm__ volatile(
        "lsl x16, x15, #4\n"
        "mov x17, sp\n"
        "1:\n"
        "cmp x16, #0x1000\n"
        "b.lo 2f\n"
        "sub x17, x17, #0x1000\n"
        "str xzr, [x17]\n"
        "sub x16, x16, #0x1000\n"
        "b 1b\n"
        "2:\n"
        "sub x17, x17, x16\n"
        "str xzr, [x17]\n"
        "ret\n"
    );
}

static __int128 w_a64_divti3(__int128 a, __int128 b) { return a / b; }
static unsigned __int128 w_a64_udivti3(unsigned __int128 a, unsigned __int128 b) { return a / b; }
static __int128 w_a64_modti3(__int128 a, __int128 b) { return a % b; }
static unsigned __int128 w_a64_umodti3(unsigned __int128 a, unsigned __int128 b) { return a % b; }

static void w_a64_pir_udivti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    unsigned __int128 a = ((unsigned __int128)ahi << 64u) | alo;
    unsigned __int128 b = ((unsigned __int128)bhi << 64u) | blo;
    unsigned __int128 q = a / b;
    out[0] = (uint64_t)q;
    out[1] = (uint64_t)(q >> 64u);
}
static void w_a64_pir_divti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    __int128 a = (__int128)(((unsigned __int128)ahi << 64u) | alo);
    __int128 b = (__int128)(((unsigned __int128)bhi << 64u) | blo);
    __int128 q = a / b;
    out[0] = (uint64_t)(unsigned __int128)q;
    out[1] = (uint64_t)((unsigned __int128)q >> 64u);
}
static void w_a64_pir_umodti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    unsigned __int128 a = ((unsigned __int128)ahi << 64u) | alo;
    unsigned __int128 b = ((unsigned __int128)bhi << 64u) | blo;
    unsigned __int128 r = a % b;
    out[0] = (uint64_t)r;
    out[1] = (uint64_t)(r >> 64u);
}
static void w_a64_pir_modti3(uint64_t *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    __int128 a = (__int128)(((unsigned __int128)ahi << 64u) | alo);
    __int128 b = (__int128)(((unsigned __int128)bhi << 64u) | blo);
    __int128 r = a % b;
    out[0] = (uint64_t)(unsigned __int128)r;
    out[1] = (uint64_t)((unsigned __int128)r >> 64u);
}

static void __attribute__((naked)) w_a64_setjmp(void) {
    __asm__ volatile(
        "stp x19, x20, [x0, #0]\n"
        "stp x21, x22, [x0, #16]\n"
        "stp x23, x24, [x0, #32]\n"
        "stp x25, x26, [x0, #48]\n"
        "stp x27, x28, [x0, #64]\n"
        "stp x29, x30, [x0, #80]\n"
        "mov x1, sp\n"
        "str x1, [x0, #96]\n"
        "stp d8, d9, [x0, #104]\n"
        "stp d10, d11, [x0, #120]\n"
        "stp d12, d13, [x0, #136]\n"
        "stp d14, d15, [x0, #152]\n"
        "mov w0, #0\n"
        "ret\n"
    );
}

static void __attribute__((naked)) w_a64_longjmp(void) {
    __asm__ volatile(
        "ldp x19, x20, [x0, #0]\n"
        "ldp x21, x22, [x0, #16]\n"
        "ldp x23, x24, [x0, #32]\n"
        "ldp x25, x26, [x0, #48]\n"
        "ldp x27, x28, [x0, #64]\n"
        "ldp x29, x30, [x0, #80]\n"
        "ldr x2, [x0, #96]\n"
        "mov sp, x2\n"
        "ldp d8, d9, [x0, #104]\n"
        "ldp d10, d11, [x0, #120]\n"
        "ldp d12, d13, [x0, #136]\n"
        "ldp d14, d15, [x0, #152]\n"
        "cmp w1, #0\n"
        "csinc w0, w1, wzr, ne\n"
        "ret\n"
    );
}

static int w_a64_printf(const char *fmt, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    uint64_t args[7] = { a1, a2, a3, a4, a5, a6, a7 };
    size_t ai = 0u;
    int total = 0;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') { putchar(*p); total++; continue; }
        p++;
        char spec[32];
        size_t sl = 0u;
        spec[sl++] = '%';
        while (*p && strchr("-+ #0123456789.*", *p) && sl + 4u < sizeof(spec)) spec[sl++] = *p++;
        int is_long = 0;
        while (*p == 'l') { is_long++; p++; }
        if (*p == 'z') { is_long = 2; p++; }
        char c = *p;
        if (!c) break;
        if (c == '%') { putchar('%'); total++; continue; }
        uint64_t v = (ai < 7u) ? args[ai++] : 0u;
        if (c == 'd' || c == 'i') {
            if (is_long >= 2) { spec[sl++]='l'; spec[sl++]='l'; spec[sl++]=c; spec[sl]=0; total += printf(spec, (long long)v); }
            else { spec[sl++]=c; spec[sl]=0; total += printf(spec, (int)v); }
        } else if (c == 'u' || c == 'x' || c == 'X' || c == 'o') {
            if (is_long >= 2) { spec[sl++]='l'; spec[sl++]='l'; spec[sl++]=c; spec[sl]=0; total += printf(spec, (unsigned long long)v); }
            else { spec[sl++]=c; spec[sl]=0; total += printf(spec, (unsigned int)v); }
        } else if (c == 'f' || c == 'F' || c == 'e' || c == 'E' || c == 'g' || c == 'G') {
            double dv; memcpy(&dv, &v, 8u);
            spec[sl++]=c; spec[sl]=0; total += printf(spec, dv);
        } else if (c == 's') {
            spec[sl++]='s'; spec[sl]=0; total += printf(spec, (const char *)(uintptr_t)v);
        } else if (c == 'p') {
            spec[sl++]='p'; spec[sl]=0; total += printf(spec, (void *)(uintptr_t)v);
        } else if (c == 'c') {
            spec[sl++]='c'; spec[sl]=0; total += printf(spec, (int)v);
        }
    }
    return total;
}

static void w_a64_atomic_load_16(const void *ptr, void *out, int32_t order) {
    (void)order; memcpy(out, ptr, 16u);
}
static void w_a64_atomic_store_16(void *ptr, const void *val, int32_t order) {
    (void)order; memcpy(ptr, val, 16u);
}
static void w_a64_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order) {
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
static uint8_t w_a64_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out, int32_t s, int32_t f) {
    (void)s; (void)f;
    uint8_t cur[16];
    memcpy(cur, ptr, 16u); memcpy(out, cur, 16u);
    uint8_t ok = (memcmp(cur, exp, 16u) == 0) ? 1u : 0u;
    if (ok) memcpy(ptr, des, 16u);
    return ok;
}

typedef struct { const char *name; void *addr; bool is_func; } HostShim;
static const HostShim HOST_SHIMS[] = {
    { "malloc", (void *)malloc, true },
    { "calloc", (void *)calloc, true },
    { "realloc", (void *)realloc, true },
    { "free", (void *)free, true },
    { "memcpy", (void *)memcpy, true },
    { "memmove", (void *)memmove, true },
    { "memset", (void *)memset, true },
    { "memcmp", (void *)memcmp, true },
    { "strlen", (void *)strlen, true },
    { "strcmp", (void *)strcmp, true },
    { "strncmp", (void *)strncmp, true },
    { "putchar", (void *)putchar, true },
    { "puts", (void *)puts, true },
    { "printf", (void *)w_a64_printf, true },
    { "abort", (void *)abort, true },
    { "exit", (void *)exit, true },
    { "sin", (void *)sin, true },
    { "cos", (void *)cos, true },
    { "sqrt", (void *)sqrt, true },
    { "sqrtf", (void *)sqrtf, true },
    { "fabs", (void *)fabs, true },
    { "fabsf", (void *)fabsf, true },
    { "floor", (void *)floor, true },
    { "floorf", (void *)floorf, true },
    { "ceil", (void *)ceil, true },
    { "ceilf", (void *)ceilf, true },
    { "trunc", (void *)trunc, true },
    { "truncf", (void *)truncf, true },
    { "round", (void *)round, true },
    { "roundf", (void *)roundf, true },
    { "fma", (void *)fma, true },
    { "fmaf", (void *)fmaf, true },
    { "fmin", (void *)fmin, true },
    { "fminf", (void *)fminf, true },
    { "fmax", (void *)fmax, true },
    { "fmaxf", (void *)fmaxf, true },
    { "fmod", (void *)fmod, true },
    { "fmodf", (void *)fmodf, true },
    { "pow", (void *)pow, true },
    { "__divti3", (void *)w_a64_divti3, true },
    { "__udivti3", (void *)w_a64_udivti3, true },
    { "__modti3", (void *)w_a64_modti3, true },
    { "__umodti3", (void *)w_a64_umodti3, true },
    { "__pir_divti3", (void *)w_a64_pir_divti3, true },
    { "__pir_udivti3", (void *)w_a64_pir_udivti3, true },
    { "__pir_modti3", (void *)w_a64_pir_modti3, true },
    { "__pir_umodti3", (void *)w_a64_pir_umodti3, true },
    { "__pir_atomic_load_16", (void *)w_a64_atomic_load_16, true },
    { "__pir_atomic_store_16", (void *)w_a64_atomic_store_16, true },
    { "__pir_atomic_rmw_16", (void *)w_a64_atomic_rmw_16, true },
    { "__pir_atomic_cmpxchg_16", (void *)w_a64_atomic_cmpxchg_16, true },
    { "__chkstk", (void *)w_a64_chkstk, true },
    { "__pir_setjmp", (void *)w_a64_setjmp, true },
    { "__pir_longjmp", (void *)w_a64_longjmp, true },
    { "setjmp", (void *)w_a64_setjmp, true },
    { "longjmp", (void *)w_a64_longjmp, true },
    { "_tls_index", NULL, false },
    { "_fltused", NULL, false },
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
        fprintf(stderr, "win64_a64_coff_run: arena overflow\n");
        exit(2);
    }
    *pos = p + sz;
    return arena + p;
}

static uint8_t *make_trampoline_a64(uint8_t *arena, size_t *pos, size_t cap, void *target) {
    uint8_t *p = arena_alloc(arena, pos, cap, 16u, 16u);
    /* ldr x16, .+8; br x16; .quad target */
    wr32(p + 0, 0x58000050u);
    wr32(p + 4, 0xD61F0200u);
    wr64(p + 8, (uint64_t)(uintptr_t)target);
    return p;
}

static uint32_t a64_ldst_shift(uint32_t insn) {
    uint32_t size = (insn >> 30u) & 3u;
    uint32_t is_v = (insn >> 26u) & 1u;
    if (is_v && size == 0u && ((insn >> 23u) & 1u) != 0u) return 4u; /* 128-bit q reg */
    return size;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: win64_a64_coff_run <obj1.obj> [obj2.obj ...]\n");
        return 2;
    }

    int nobjs = argc - 1;
    CoffObj *objs = (CoffObj *)calloc((size_t)nobjs, sizeof(CoffObj));
    if (!objs) return 2;

    size_t arena_cap = 32u * 1024u * 1024u;
    uint8_t *arena = (uint8_t *)mmap(NULL, arena_cap, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (arena == MAP_FAILED) { perror("mmap"); return 2; }
    size_t arena_pos = 0u;

    GlobalSym *gsyms = NULL;
    size_t ngsyms = 0u, gcap = 0u;

    for (size_t i = 0u; HOST_SHIMS[i].name != NULL; ++i) {
        if (ngsyms == gcap) {
            gcap = gcap ? gcap * 2u : 256u;
            gsyms = (GlobalSym *)realloc(gsyms, gcap * sizeof(GlobalSym));
        }
        gsyms[ngsyms].name = strdup(HOST_SHIMS[i].name);
        if (HOST_SHIMS[i].is_func) {
            gsyms[ngsyms].addr = make_trampoline_a64(arena, &arena_pos, arena_cap, HOST_SHIMS[i].addr);
        } else {
            uint8_t *slot = arena_alloc(arena, &arena_pos, arena_cap, 8u, 8u);
            memset(slot, 0, 8u);
            gsyms[ngsyms].addr = slot;
        }
        gsyms[ngsyms].is_weak = true;
        ngsyms++;
    }
    /* End of trampoline code region: align to 16KB page boundary (macOS arm64 page size!) */
    size_t tramp_end = (arena_pos + 16383u) & ~((size_t)16383u);
    arena_pos = tramp_end;

    for (int oi = 0; oi < nobjs; ++oi) {
        FILE *f = fopen(argv[oi + 1], "rb");
        if (!f) { perror(argv[oi + 1]); return 2; }
        fseek(f, 0, SEEK_END);
        long flen = ftell(f);
        fseek(f, 0, SEEK_SET);
        CoffObj *o = &objs[oi];
        o->raw_len = (size_t)flen;
        o->raw = (uint8_t *)malloc(o->raw_len);
        if (!o->raw || fread(o->raw, 1u, o->raw_len, f) != o->raw_len) return 2;
        fclose(f);

        if (rd16(o->raw) != IMAGE_FILE_MACHINE_ARM64) {
            fprintf(stderr, "win64_a64_coff_run: %s is not ARM64 COFF\n", argv[oi + 1]);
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
            size_t alloc_sz = raw_sz > 0u ? (size_t)raw_sz : 16u;
            /* Align every section to 16KB macOS arm64 page so mprotect(PROT_READ|PROT_EXEC)
             * only marks code sections RX while leaving .data/.bss RW! */
            size_t page_sz = (alloc_sz + 16383u) & ~((size_t)16383u);
            uint8_t *mem = arena_alloc(arena, &arena_pos, arena_cap, page_sz, 16384u);
            if ((chars & IMAGE_SCN_CNT_UNINITIALIZED_DATA) != 0u || raw_ptr == 0u) {
                memset(mem, 0, page_sz);
            } else {
                memcpy(mem, o->raw + raw_ptr, raw_sz);
            }
            o->sec_mem[s]     = mem;
            o->sec_size[s]    = (uint32_t)page_sz;
            o->sec_rel_off[s] = rel_ptr;
            o->sec_nrel[s]    = nrel;
            if ((chars & 0x01000000u) != 0u && nrel == 0xFFFFu && rel_ptr != 0u) {
                o->sec_nrel[s]    = rd32(o->raw + rel_ptr) - 1u;
                o->sec_rel_off[s] = rel_ptr + 10u;
            }
        }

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
                        if (gsyms[g].is_weak) { gsyms[g].addr = addr; gsyms[g].is_weak = false; }
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    if (ngsyms == gcap) {
                        gcap = gcap ? gcap * 2u : 256u;
                        gsyms = (GlobalSym *)realloc(gsyms, gcap * sizeof(GlobalSym));
                    }
                    gsyms[ngsyms].name = strdup(sname);
                    gsyms[ngsyms].addr = addr;
                    gsyms[ngsyms].is_weak = false;
                    ngsyms++;
                }
            }
            si += naux;
        }
    }

    for (int oi = 0; oi < nobjs; ++oi) {
        CoffObj *o = &objs[oi];
        for (uint16_t s = 0u; s < o->nsec; ++s) {
            for (uint32_t ri = 0u; ri < o->sec_nrel[s]; ++ri) {
                const uint8_t *re = o->raw + o->sec_rel_off[s] + (size_t)ri * 10u;
                uint32_t vaddr = rd32(re);
                uint32_t symi  = rd32(re + 4);
                uint16_t rtype = rd16(re + 8);
                if (rtype == IMAGE_REL_ARM64_ABSOLUTE) continue;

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
                        if (strcmp(gsyms[g].name, sname) == 0) { target = gsyms[g].addr; break; }
                    }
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
                        fprintf(stderr, "win64_a64_coff_run: unresolved symbol '%s'\n", sname);
                        return 2;
                    }
                }

                uint8_t *loc = o->sec_mem[s] + vaddr;
                switch (rtype) {
                    case IMAGE_REL_ARM64_ADDR32:
                    case IMAGE_REL_ARM64_ADDR32NB: {
                        uint32_t addend = rd32(loc);
                        wr32(loc, (uint32_t)((uintptr_t)target - (uintptr_t)arena) + addend);
                        break;
                    }
                    case IMAGE_REL_ARM64_ADDR64: {
                        uint64_t addend = rd64(loc);
                        wr64(loc, (uint64_t)(uintptr_t)target + addend);
                        break;
                    }
                    case IMAGE_REL_ARM64_BRANCH26: {
                        uint32_t insn = rd32(loc);
                        int64_t disp = (int64_t)((intptr_t)target - (intptr_t)loc);
                        uint32_t imm26 = (uint32_t)((disp >> 2) & 0x03FFFFFF);
                        wr32(loc, (insn & 0xFC000000u) | imm26);
                        break;
                    }
                    case IMAGE_REL_ARM64_PAGEBASE_REL21: {
                        uint32_t insn = rd32(loc);
                        /* Extract existing 21-bit signed page addend encoded in ADRP (COFF section-relative sym) */
                        uint32_t cur_lo = (insn >> 29u) & 3u;
                        uint32_t cur_hi = (insn >> 5u) & 0x7FFFFu;
                        int32_t cur_imm = (int32_t)((cur_hi << 2u) | cur_lo);
                        if (cur_imm & 0x100000) cur_imm |= ~0x1FFFFF;
                        uint64_t taddr = (uint64_t)(uintptr_t)target + (uint64_t)(int64_t)cur_imm;
                        uint64_t tpage = taddr & ~UINT64_C(4095);
                        uint64_t ppage = (uint64_t)(uintptr_t)loc & ~UINT64_C(4095);
                        int64_t delta = (int64_t)(tpage - ppage) >> 12;
                        uint32_t immlo = (uint32_t)(delta & 3) << 29u;
                        uint32_t immhi = (uint32_t)((delta >> 2) & 0x7FFFF) << 5u;
                        wr32(loc, (insn & 0x9F00001Fu) | immlo | immhi);
                        break;
                    }
                    case IMAGE_REL_ARM64_PAGEOFFSET_12A: {
                        uint32_t insn = rd32(loc);
                        uint32_t cur_addend = (insn >> 10u) & 0xFFFu;
                        uint32_t off = ((uint32_t)((uintptr_t)target) + cur_addend) & 0xFFFu;
                        wr32(loc, (insn & ~(0xFFFu << 10u)) | (off << 10u));
                        break;
                    }
                    case IMAGE_REL_ARM64_PAGEOFFSET_12L: {
                        uint32_t insn = rd32(loc);
                        uint32_t sh = a64_ldst_shift(insn);
                        uint32_t cur_addend = ((insn >> 10u) & 0xFFFu) << sh;
                        uint32_t off = ((((uint32_t)(uintptr_t)target) + cur_addend) & 0xFFFu) >> sh;
                        wr32(loc, (insn & ~(0xFFFu << 10u)) | (off << 10u));
                        break;
                    }
                    case IMAGE_REL_ARM64_SECTION: {
                        wr16(loc, (uint16_t)(secno > 0 ? secno : 1));
                        break;
                    }
                    case IMAGE_REL_ARM64_SECREL: {
                        uint32_t addend = rd32(loc);
                        wr32(loc, secrel_off + addend);
                        break;
                    }
                    case IMAGE_REL_ARM64_SECREL_HIGH12A: {
                        uint32_t insn = rd32(loc);
                        uint32_t hi = (secrel_off >> 12u) & 0xFFFu;
                        wr32(loc, (insn & ~(0xFFFu << 10u)) | (hi << 10u));
                        break;
                    }
                    case IMAGE_REL_ARM64_SECREL_LOW12A: {
                        uint32_t insn = rd32(loc);
                        uint32_t lo = secrel_off & 0xFFFu;
                        wr32(loc, (insn & ~(0xFFFu << 10u)) | (lo << 10u));
                        break;
                    }
                    default:
                        fprintf(stderr, "win64_a64_coff_run: unsupported reloc 0x%x\n", rtype);
                        return 2;
                }
            }
        }
    }

    uint8_t *main_addr = NULL;
    for (size_t g = 0u; g < ngsyms; ++g) {
        if (strcmp(gsyms[g].name, "main") == 0 && !gsyms[g].is_weak) {
            main_addr = gsyms[g].addr;
            break;
        }
    }
    if (!main_addr) {
        fprintf(stderr, "win64_a64_coff_run: symbol 'main' not found\n");
        return 2;
    }

    /* W^X: mark trampoline page(s) and executable COFF sections RX; leave .data/.bss RW! */
    if (tramp_end > 0u && mprotect(arena, tramp_end, PROT_READ | PROT_EXEC) != 0) {
        perror("mprotect tramp");
        return 2;
    }
    for (int oi = 0; oi < nobjs; ++oi) {
        CoffObj *o = &objs[oi];
        uint16_t opt_sz = rd16(o->raw + 16);
        size_t sh_base = 20u + (size_t)opt_sz;
        for (uint16_t s = 0u; s < o->nsec; ++s) {
            const uint8_t *sh = o->raw + sh_base + (size_t)s * 40u;
            uint32_t chars = rd32(sh + 36);
            if ((chars & 0x20000000u) != 0u) { /* IMAGE_SCN_MEM_EXECUTE */
                if (mprotect(o->sec_mem[s], o->sec_size[s], PROT_READ | PROT_EXEC) != 0) {
                    perror("mprotect code");
                    return 2;
                }
            }
        }
    }
    sys_icache_invalidate(arena, arena_pos);

    typedef int (*MainFn)(void);
    MainFn fn = (MainFn)(uintptr_t)main_addr;
    int rc = fn();
    fflush(stdout);
    return rc;
}
