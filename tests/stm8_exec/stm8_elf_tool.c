/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * STM8 ELF32 Helper Tool (strict C99, zero external dependencies):
 *   1. --emit-crt [--i16 | --i32 | --sret] <out.o>
 *      Emits ELF32 (EM_STM8=186, Big-Endian) startup/reset-vector/setjmp/longjmp object.
 *   2. --elf2ihx <in.elf> <out.ihx>
 *      Converts a pirld-linked STM8 ELF32 executable to Intel HEX for ucsim_stm8.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EM_STM8    186u
#define R_STM8_16  2u

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} Buf;

static void b_u8(Buf *b, uint8_t v) {
    if (b->len == b->cap) {
        b->cap = b->cap ? b->cap * 2u : 256u;
        b->data = (uint8_t *)realloc(b->data, b->cap);
        if (!b->data) abort();
    }
    b->data[b->len++] = v;
}

static void b_u16_be(Buf *b, uint16_t v) {
    b_u8(b, (uint8_t)((v >> 8u) & 0xFFu));
    b_u8(b, (uint8_t)(v & 0xFFu));
}

static void b_u32_be(Buf *b, uint32_t v) {
    b_u8(b, (uint8_t)((v >> 24u) & 0xFFu));
    b_u8(b, (uint8_t)((v >> 16u) & 0xFFu));
    b_u8(b, (uint8_t)((v >> 8u)  & 0xFFu));
    b_u8(b, (uint8_t)(v & 0xFFu));
}

static void b_bytes(Buf *b, const void *p, size_t n) {
    const uint8_t *u = (const uint8_t *)p;
    for (size_t i = 0u; i < n; ++i) b_u8(b, u[i]);
}

static uint32_t strtab_add(Buf *st, const char *s) {
    if (st->len == 0u) b_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    b_bytes(st, s, strlen(s) + 1u);
    return off;
}

typedef struct {
    uint32_t off;
    uint32_t sym;
    uint32_t type;
    int32_t  addend;
} Rela;

typedef struct {
    Rela    *data;
    uint32_t len;
    uint32_t cap;
} RelaVec;

static void add_rela(RelaVec *rv, uint32_t off, uint32_t sym, uint32_t type, int32_t addend) {
    if (rv->len == rv->cap) {
        rv->cap = rv->cap ? rv->cap * 2u : 16u;
        rv->data = (Rela *)realloc(rv->data, (size_t)rv->cap * sizeof(Rela));
        if (!rv->data) abort();
    }
    rv->data[rv->len].off    = off;
    rv->data[rv->len].sym    = sym;
    rv->data[rv->len].type   = type;
    rv->data[rv->len].addend = addend;
    rv->len++;
}

/* Symbol indices for our CRT object (sym 0 = NULL): */
enum {
    SYM_NULL = 0,
    SYM_VECTORS,
    SYM_START,
    SYM_CALL_MAIN,
    SYM_HALT,
    SYM_SETJMP,
    SYM_LONGJMP,
    SYM_MAIN,
    SYM_EXIT,
    SYM_DATA_LOAD,
    SYM_DATA_START,
    SYM_DATA_END,
    SYM_BSS_START,
    SYM_BSS_END,
    SYM_COUNT
};

static int emit_crt_obj(int mode /* 0=i16, 1=i32, 2=sret */, const char *out_path) {
    Buf vec = {0}, txt = {0}, strtab = {0}, shstrtab = {0};
    RelaVec r_vec = {0}, r_txt = {0};

    /* .vectors: 82 00 rel16(_start) */
    b_u8(&vec, 0x82u);
    b_u8(&vec, 0x00u);
    add_rela(&r_vec, (uint32_t)vec.len, SYM_START, R_STM8_16, 0);
    b_u16_be(&vec, 0u);

    /* .text.startup: _start */
    uint32_t off_start = (uint32_t)txt.len;
    /* ldw x, #0x17FF; ldw sp, x */
    b_u8(&txt, 0xAEu); b_u16_be(&txt, 0x17FFu);
    b_u8(&txt, 0x94u);
    /* mov 0x5235, #0x08 (UART1 TEN); mov 0x5245, #0x08 (UART3 TEN) */
    b_u8(&txt, 0x35u); b_u8(&txt, 0x08u); b_u16_be(&txt, 0x5235u);
    b_u8(&txt, 0x35u); b_u8(&txt, 0x08u); b_u16_be(&txt, 0x5245u);

    /* Copy .data from Flash LMA to RAM VMA */
    b_u8(&txt, 0xAEu); add_rela(&r_txt, (uint32_t)txt.len, SYM_DATA_LOAD, R_STM8_16, 0); b_u16_be(&txt, 0u);
    b_u8(&txt, 0x90u); b_u8(&txt, 0xAEu); add_rela(&r_txt, (uint32_t)txt.len, SYM_DATA_START, R_STM8_16, 0); b_u16_be(&txt, 0u);
    /* loop: cpw y, #__data_end (4B); jruge +8 (2B); ld a,(x) (1B); ld (y),a (2B); incw x (1B); incw y (2B); jra -14 (2B) */
    b_u8(&txt, 0x90u); b_u8(&txt, 0xA3u); add_rela(&r_txt, (uint32_t)txt.len, SYM_DATA_END, R_STM8_16, 0); b_u16_be(&txt, 0u);
    b_u8(&txt, 0x24u); b_u8(&txt, 0x08u);
    b_u8(&txt, 0xF6u);
    b_u8(&txt, 0x90u); b_u8(&txt, 0xF7u);
    b_u8(&txt, 0x5Cu);
    b_u8(&txt, 0x90u); b_u8(&txt, 0x5Cu);
    b_u8(&txt, 0x20u); b_u8(&txt, 0xF2u);

    /* Zero .bss */
    b_u8(&txt, 0xAEu); add_rela(&r_txt, (uint32_t)txt.len, SYM_BSS_START, R_STM8_16, 0); b_u16_be(&txt, 0u);
    /* loop: cpw x, #__bss_end (3B); jruge +5 (2B); clr a (1B); ld (x),a (1B); incw x (1B); jra -10 (2B) */
    b_u8(&txt, 0xA3u); add_rela(&r_txt, (uint32_t)txt.len, SYM_BSS_END, R_STM8_16, 0); b_u16_be(&txt, 0u);
    b_u8(&txt, 0x24u); b_u8(&txt, 0x05u);
    b_u8(&txt, 0x4Fu);
    b_u8(&txt, 0xF7u);
    b_u8(&txt, 0x5Cu);
    b_u8(&txt, 0x20u); b_u8(&txt, 0xF6u);

    /* call __pir_stm8_call_main; call __pir_stm8_exit; break */
    b_u8(&txt, 0xCDu); add_rela(&r_txt, (uint32_t)txt.len, SYM_CALL_MAIN, R_STM8_16, 0); b_u16_be(&txt, 0u);
    b_u8(&txt, 0xCDu); add_rela(&r_txt, (uint32_t)txt.len, SYM_EXIT, R_STM8_16, 0); b_u16_be(&txt, 0u);
    b_u8(&txt, 0x8Bu);
    uint32_t sz_start = (uint32_t)txt.len - off_start;

    /* __pir_stm8_call_main */
    uint32_t off_call_main = (uint32_t)txt.len;
    if (mode == 2) {
        /* PIR-CC i32 main: allocate 4-byte sret buffer at [SP+1..SP+4], pass ptr in r0,
         * call main, load big-endian low 16 bits from [SP+3..SP+4] into r0. */
        b_u8(&txt, 0x52u); b_u8(&txt, 0x04u); /* subw sp, #4 */
        b_u8(&txt, 0x96u);                    /* ldw x, sp */
        b_u8(&txt, 0x5Cu);                    /* incw x */
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x00u); /* ldw 0x00, x */
        b_u8(&txt, 0x5Fu);                    /* clrw x */
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x02u); /* ldw 0x02, x */
        b_u8(&txt, 0xCDu); add_rela(&r_txt, (uint32_t)txt.len, SYM_MAIN, R_STM8_16, 0); b_u16_be(&txt, 0u);
        b_u8(&txt, 0x1Eu); b_u8(&txt, 0x03u); /* ldw x, (3, sp) */
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x00u); /* ldw 0x00, x */
        b_u8(&txt, 0x5Bu); b_u8(&txt, 0x04u); /* addw sp, #4 */
        b_u8(&txt, 0x81u);                    /* ret */
    } else if (mode == 1) {
        /* C-CC i32 main: high 16 bits in r0, low 16 bits in r1 (0x02:0x03) -> move r1 to r0! */
        b_u8(&txt, 0x5Fu);
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x00u);
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x02u);
        b_u8(&txt, 0xCDu); add_rela(&r_txt, (uint32_t)txt.len, SYM_MAIN, R_STM8_16, 0); b_u16_be(&txt, 0u);
        b_u8(&txt, 0xBEu); b_u8(&txt, 0x02u);
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x00u);
        b_u8(&txt, 0x81u);
    } else {
        /* i16 / i8 main: return value in r0 (0x00:0x01) */
        b_u8(&txt, 0x5Fu);
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x00u);
        b_u8(&txt, 0xBFu); b_u8(&txt, 0x02u);
        b_u8(&txt, 0xCDu); add_rela(&r_txt, (uint32_t)txt.len, SYM_MAIN, R_STM8_16, 0); b_u16_be(&txt, 0u);
        b_u8(&txt, 0x81u);
    }
    uint32_t sz_call_main = (uint32_t)txt.len - off_call_main;

    /* __pir_stm8_halt: break; jra -3 */
    uint32_t off_halt = (uint32_t)txt.len;
    b_u8(&txt, 0x8Bu);
    b_u8(&txt, 0x20u); b_u8(&txt, 0xFDu);
    uint32_t sz_halt = (uint32_t)txt.len - off_halt;

    /* __pir_setjmp(jb in r0) */
    uint32_t off_setjmp = (uint32_t)txt.len;
    static const uint8_t CS_ZP[8] = { 0x08u, 0x0Au, 0x0Cu, 0x0Eu, 0x10u, 0x12u, 0x1Au, 0x1Cu };
    b_u8(&txt, 0xBEu); b_u8(&txt, 0x00u); /* ldw x, r0 */
    for (uint32_t i = 0u; i < 8u; ++i) {
        b_u8(&txt, 0x90u); b_u8(&txt, 0xBEu); b_u8(&txt, CS_ZP[i]);
        if (i == 0u) { b_u8(&txt, 0xFFu); }
        else         { b_u8(&txt, 0xEFu); b_u8(&txt, (uint8_t)(i * 2u)); }
    }
    /* ldw y, sp; ldw (16, x), y */
    b_u8(&txt, 0x90u); b_u8(&txt, 0x96u);
    b_u8(&txt, 0xEFu); b_u8(&txt, 16u);
    /* ldw y, (1, sp); ldw (18, x), y */
    b_u8(&txt, 0x16u); b_u8(&txt, 1u);
    b_u8(&txt, 0xEFu); b_u8(&txt, 18u);
    /* return i32 0 in (r0=hi16, r1=lo16) */
    b_u8(&txt, 0x5Fu); b_u8(&txt, 0xBFu); b_u8(&txt, 0x00u);
    b_u8(&txt, 0xBFu); b_u8(&txt, 0x02u);
    b_u8(&txt, 0x81u);
    uint32_t sz_setjmp = (uint32_t)txt.len - off_setjmp;

    /* __pir_longjmp(jb in r0, val in r1) */
    uint32_t off_longjmp = (uint32_t)txt.len;
    b_u8(&txt, 0xBEu); b_u8(&txt, 0x00u); /* ldw x, r0 */
    b_u8(&txt, 0xBFu); b_u8(&txt, 0x1Eu); /* ldw T0, x */
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (i > 0u) { b_u8(&txt, 0xBEu); b_u8(&txt, 0x1Eu); }
        if (i == 0u) { b_u8(&txt, 0xFEu); }
        else         { b_u8(&txt, 0xEEu); b_u8(&txt, (uint8_t)(i * 2u)); }
        b_u8(&txt, 0xBFu); b_u8(&txt, CS_ZP[i]);
    }
    /* Restore SP and return address */
    b_u8(&txt, 0xBEu); b_u8(&txt, 0x1Eu); b_u8(&txt, 0xEEu); b_u8(&txt, 16u); b_u8(&txt, 0x94u);
    b_u8(&txt, 0xBEu); b_u8(&txt, 0x1Eu); b_u8(&txt, 0xEEu); b_u8(&txt, 18u); b_u8(&txt, 0x1Fu); b_u8(&txt, 1u);
    /* val in r1 (0x02): if 0 -> 1, return i32 val in (r0=0, r1=val), ret */
    b_u8(&txt, 0xBEu); b_u8(&txt, 0x02u);
    b_u8(&txt, 0x5Du);
    b_u8(&txt, 0x26u); b_u8(&txt, 0x01u); /* jrne +1 */
    b_u8(&txt, 0x5Cu);                    /* incw x */
    b_u8(&txt, 0xBFu); b_u8(&txt, 0x02u); /* r1 = lo16 */
    b_u8(&txt, 0x5Fu);
    b_u8(&txt, 0xBFu); b_u8(&txt, 0x00u); /* r0 = hi16 (0) */
    b_u8(&txt, 0x81u);
    uint32_t sz_longjmp = (uint32_t)txt.len - off_longjmp;

    /* Build ELF32 Big-Endian relocatable object:
     * Sec 0: NULL
     * Sec 1: .vectors
     * Sec 2: .text.startup
     * Sec 3: .rela.vectors
     * Sec 4: .rela.text.startup
     * Sec 5: .symtab
     * Sec 6: .strtab
     * Sec 7: .shstrtab
     */
    uint32_t sn_vec    = strtab_add(&shstrtab, ".vectors");
    uint32_t sn_txt    = strtab_add(&shstrtab, ".text.startup");
    uint32_t sn_rvec   = strtab_add(&shstrtab, ".rela.vectors");
    uint32_t sn_rtxt   = strtab_add(&shstrtab, ".rela.text.startup");
    uint32_t sn_symtab = strtab_add(&shstrtab, ".symtab");
    uint32_t sn_strtab = strtab_add(&shstrtab, ".strtab");
    uint32_t sn_shstr  = strtab_add(&shstrtab, ".shstrtab");

    Buf symtab = {0}, rvec_b = {0}, rtxt_b = {0};
    for (uint32_t i = 0u; i < r_vec.len; ++i) {
        b_u32_be(&rvec_b, r_vec.data[i].off);
        b_u32_be(&rvec_b, (r_vec.data[i].sym << 8u) | (r_vec.data[i].type & 0xFFu));
        b_u32_be(&rvec_b, (uint32_t)r_vec.data[i].addend);
    }
    for (uint32_t i = 0u; i < r_txt.len; ++i) {
        b_u32_be(&rtxt_b, r_txt.data[i].off);
        b_u32_be(&rtxt_b, (r_txt.data[i].sym << 8u) | (r_txt.data[i].type & 0xFFu));
        b_u32_be(&rtxt_b, (uint32_t)r_txt.data[i].addend);
    }

    static const char *const SYM_NAMES[SYM_COUNT] = {
        "", "_vectors", "_start", "__pir_stm8_call_main", "__pir_stm8_halt",
        "__pir_setjmp", "__pir_longjmp", "main", "__pir_stm8_exit",
        "__data_load_start", "__data_start", "__data_end", "__bss_start", "__bss_end"
    };
    uint32_t sym_val[SYM_COUNT] = {
        0u, 0u, off_start, off_call_main, off_halt, off_setjmp, off_longjmp,
        0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    uint32_t sym_sz[SYM_COUNT] = {
        0u, 4u, sz_start, sz_call_main, sz_halt, sz_setjmp, sz_longjmp,
        0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    uint16_t sym_sh[SYM_COUNT] = {
        0u, 1u, 2u, 2u, 2u, 2u, 2u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    uint8_t sym_info[SYM_COUNT] = {
        0u,
        (1u << 4u) | 0u, /* GLOBAL NOTYPE */
        (1u << 4u) | 2u, /* GLOBAL FUNC */
        (1u << 4u) | 2u,
        (1u << 4u) | 2u,
        (1u << 4u) | 2u,
        (1u << 4u) | 2u,
        (1u << 4u) | 0u, (1u << 4u) | 0u,
        (1u << 4u) | 0u, (1u << 4u) | 0u, (1u << 4u) | 0u, (1u << 4u) | 0u, (1u << 4u) | 0u
    };

    for (uint32_t i = 0u; i < SYM_COUNT; ++i) {
        uint32_t noff = (i == 0u) ? 0u : strtab_add(&strtab, SYM_NAMES[i]);
        b_u32_be(&symtab, noff);
        b_u32_be(&symtab, sym_val[i]);
        b_u32_be(&symtab, sym_sz[i]);
        b_u8(&symtab, sym_info[i]);
        b_u8(&symtab, 0u);
        b_u16_be(&symtab, sym_sh[i]);
    }

    uint32_t off_vec_s    = 52u;
    uint32_t off_txt_s    = (off_vec_s + (uint32_t)vec.len + 3u) & ~3u;
    uint32_t off_rvec_s   = (off_txt_s + (uint32_t)txt.len + 3u) & ~3u;
    uint32_t off_rtxt_s   = off_rvec_s + (uint32_t)rvec_b.len;
    uint32_t off_symtab_s = off_rtxt_s + (uint32_t)rtxt_b.len;
    uint32_t off_strtab_s = off_symtab_s + (uint32_t)symtab.len;
    uint32_t off_shstr_s  = off_strtab_s + (uint32_t)strtab.len;
    uint32_t off_shdrs    = (off_shstr_s + (uint32_t)shstrtab.len + 3u) & ~3u;

    Buf elf = {0};
    /* ELF32 header (52 bytes) */
    static const uint8_t IDENT[16] = {
        0x7Fu, 'E', 'L', 'F', 1u /*ELF32*/, 2u /*MSB*/, 1u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    b_bytes(&elf, IDENT, 16u);
    b_u16_be(&elf, 1u);       /* ET_REL */
    b_u16_be(&elf, EM_STM8);
    b_u32_be(&elf, 1u);       /* EV_CURRENT */
    b_u32_be(&elf, 0u);       /* e_entry */
    b_u32_be(&elf, 0u);       /* e_phoff */
    b_u32_be(&elf, off_shdrs);
    b_u32_be(&elf, 0u);       /* e_flags */
    b_u16_be(&elf, 52u);      /* e_ehsize */
    b_u16_be(&elf, 0u);       /* e_phentsize */
    b_u16_be(&elf, 0u);       /* e_phnum */
    b_u16_be(&elf, 40u);      /* e_shentsize */
    b_u16_be(&elf, 8u);       /* e_shnum */
    b_u16_be(&elf, 7u);       /* e_shstrndx */

    b_bytes(&elf, vec.data, vec.len);
    while (elf.len < off_txt_s) b_u8(&elf, 0u);
    b_bytes(&elf, txt.data, txt.len);
    while (elf.len < off_rvec_s) b_u8(&elf, 0u);
    b_bytes(&elf, rvec_b.data, rvec_b.len);
    b_bytes(&elf, rtxt_b.data, rtxt_b.len);
    b_bytes(&elf, symtab.data, symtab.len);
    b_bytes(&elf, strtab.data, strtab.len);
    b_bytes(&elf, shstrtab.data, shstrtab.len);
    while (elf.len < off_shdrs) b_u8(&elf, 0u);

    /* Helper to emit ELF32 section header (40 bytes) */
    uint32_t sh[8][10] = {
        { 0u,        0u, 0u,   0u, 0u,           0u,                    0u, 0u, 0u, 0u },
        { sn_vec,    1u, 6u,   0u, off_vec_s,    (uint32_t)vec.len,     0u, 0u, 1u, 0u },
        { sn_txt,    1u, 6u,   0u, off_txt_s,    (uint32_t)txt.len,     0u, 0u, 1u, 0u },
        { sn_rvec,   4u, 0u,   0u, off_rvec_s,   (uint32_t)rvec_b.len,  5u, 1u, 4u, 12u },
        { sn_rtxt,   4u, 0u,   0u, off_rtxt_s,   (uint32_t)rtxt_b.len,  5u, 2u, 4u, 12u },
        { sn_symtab, 2u, 0u,   0u, off_symtab_s, (uint32_t)symtab.len,  6u, 1u, 4u, 16u },
        { sn_strtab, 3u, 0u,   0u, off_strtab_s, (uint32_t)strtab.len,  0u, 0u, 1u, 0u },
        { sn_shstr,  3u, 0u,   0u, off_shstr_s,  (uint32_t)shstrtab.len,0u, 0u, 1u, 0u },
    };
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 10; ++j) b_u32_be(&elf, sh[i][j]);
    }

    FILE *f = fopen(out_path, "wb");
    if (!f || fwrite(elf.data, 1u, elf.len, f) != elf.len || fclose(f) != 0) {
        fprintf(stderr, "stm8_elf_tool: failed to write '%s'\n", out_path);
        return 1;
    }

    free(vec.data); free(txt.data); free(strtab.data); free(shstrtab.data);
    free(symtab.data); free(rvec_b.data); free(rtxt_b.data); free(elf.data);
    free(r_vec.data); free(r_txt.data);
    return 0;
}

static uint16_t rd_u16_be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
}

static uint32_t rd_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u)  |  (uint32_t)p[3];
}

static int elf2ihx(const char *in_path, const char *out_path) {
    FILE *fi = fopen(in_path, "rb");
    if (!fi) { fprintf(stderr, "stm8_elf_tool: cannot open '%s'\n", in_path); return 1; }
    fseek(fi, 0, SEEK_END);
    long sz_l = ftell(fi);
    fseek(fi, 0, SEEK_SET);
    if (sz_l < 52) { fclose(fi); fprintf(stderr, "stm8_elf_tool: invalid ELF\n"); return 1; }
    size_t sz = (size_t)sz_l;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf || fread(buf, 1u, sz, fi) != sz) {
        free(buf); fclose(fi);
        fprintf(stderr, "stm8_elf_tool: read error\n");
        return 1;
    }
    fclose(fi);

    if (buf[0] != 0x7Fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F' ||
        buf[4] != 1u || buf[5] != 2u || rd_u16_be(buf + 18) != EM_STM8) {
        free(buf);
        fprintf(stderr, "stm8_elf_tool: not a big-endian STM8 ELF32 file\n");
        return 1;
    }

    uint32_t phoff     = rd_u32_be(buf + 28);
    uint16_t phentsize = rd_u16_be(buf + 42);
    uint16_t phnum     = rd_u16_be(buf + 44);

    FILE *fo = fopen(out_path, "wb");
    if (!fo) { free(buf); fprintf(stderr, "stm8_elf_tool: cannot write '%s'\n", out_path); return 1; }

    for (uint16_t i = 0u; i < phnum; ++i) {
        uint32_t po = phoff + (uint32_t)i * (uint32_t)phentsize;
        if (po + 32u > sz) continue;
        uint32_t p_type   = rd_u32_be(buf + po + 0);
        uint32_t p_offset = rd_u32_be(buf + po + 4);
        uint32_t p_paddr  = rd_u32_be(buf + po + 12);
        uint32_t p_filesz = rd_u32_be(buf + po + 16);
        if (p_type != 1u /* PT_LOAD */ || p_filesz == 0u) continue;
        if (p_offset + p_filesz > sz) {
            fclose(fo); free(buf);
            fprintf(stderr, "stm8_elf_tool: truncated PT_LOAD segment\n");
            return 1;
        }
        if (p_paddr + p_filesz > 0x10000u) {
            fclose(fo); free(buf);
            fprintf(stderr, "stm8_elf_tool: image overflows 16-bit Flash (0x%04x..0x%05x)\n",
                    p_paddr, p_paddr + p_filesz);
            return 2;
        }
        uint32_t pos = 0u;
        while (pos < p_filesz) {
            uint32_t chunk = p_filesz - pos;
            if (chunk > 16u) chunk = 16u;
            uint32_t addr = p_paddr + pos;
            uint8_t csum = (uint8_t)(chunk + ((addr >> 8u) & 0xFFu) + (addr & 0xFFu));
            fprintf(fo, ":%02X%04X00", (unsigned)chunk, (unsigned)addr);
            for (uint32_t k = 0u; k < chunk; ++k) {
                uint8_t byte = buf[p_offset + pos + k];
                csum = (uint8_t)(csum + byte);
                fprintf(fo, "%02X", (unsigned)byte);
            }
            fprintf(fo, "%02X\n", (unsigned)(uint8_t)(0u - csum));
            pos += chunk;
        }
    }
    fputs(":00000001FF\n", fo);
    fclose(fo);
    free(buf);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--emit-crt") == 0) {
        int mode = 0;
        const char *out_path = NULL;
        if (argc == 4 && strcmp(argv[2], "--i16") == 0)       { mode = 0; out_path = argv[3]; }
        else if (argc == 4 && strcmp(argv[2], "--i32") == 0)  { mode = 1; out_path = argv[3]; }
        else if (argc == 4 && strcmp(argv[2], "--sret") == 0) { mode = 2; out_path = argv[3]; }
        else if (argc == 3)                                   { mode = 0; out_path = argv[2]; }
        else { fprintf(stderr, "usage: stm8_elf_tool --emit-crt [--i16|--i32|--sret] out.o\n"); return 1; }
        return emit_crt_obj(mode, out_path);
    }
    if (argc == 4 && strcmp(argv[1], "--elf2ihx") == 0) {
        return elf2ihx(argv[2], argv[3]);
    }
    fprintf(stderr, "usage: stm8_elf_tool (--emit-crt [--i16|--i32|--sret] out.o | --elf2ihx in.elf out.ihx)\n");
    return 1;
}
