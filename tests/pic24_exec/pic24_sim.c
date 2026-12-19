/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Exact Microchip PIC24 / dsPIC (EM_DSPIC = 118) ELF32 CPU Simulator & CRT Emitter.
 *
 * Modes:
 *   pic24_sim --emit-crt [--i16 | --i32 | --sret] <out.o>
 *       Emit standalone EM_DSPIC ELF32 CRT object (_start, __pir_mcu16_putc,
 *       __pir_mcu16_exit, __pir_setjmp, __pir_longjmp).
 *   pic24_sim [--max-steps N] <prog.elf>
 *       Load EM_DSPIC ELF32 executable (FLASH VMA < 0x800000 -> PC = VMA/2;
 *       RAM/PSV VMA >= 0x800000 -> data[VMA & 0xFFFF]), execute exact 24-bit
 *       PIC24 instructions, capture MMIO stdout (0x0200), and exit with MMIO
 *       exit code (0x0202) or 132 on BREAK.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EM_DSPIC          118u
#define R_DSPIC_CALL23    6u
#define R_DSPIC_PCREL16   7u

#define MMIO_PUTC_ADDR    0x0200u
#define MMIO_EXIT_ADDR    0x0202u

#define PROG_MAX_WORDS    131072u /* 128K 24-bit instructions (PC 0..0x3FFFE) */

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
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

/* =========================================================================
 * Minimal ELF32 EM_DSPIC CRT Object Emitter
 * ========================================================================= */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} Buf;

static void b_push(Buf *b, const void *src, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2u : 256u;
        while (nc < b->len + n) nc *= 2u;
        b->data = (uint8_t *)realloc(b->data, nc);
        if (!b->data) abort();
        b->cap = nc;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void b_u16(Buf *b, uint16_t v) { uint8_t t[2]; wr16(t, v); b_push(b, t, 2u); }
static void b_u32(Buf *b, uint32_t v) { uint8_t t[4]; wr32(t, v); b_push(b, t, 4u); }
static void b_iw(Buf *b, uint32_t iw) { b_u32(b, iw & 0x00FFFFFFu); }

static uint32_t b_str(Buf *st, const char *s) {
    if (st->len == 0u) { uint8_t z = 0u; b_push(st, &z, 1u); }
    uint32_t off = (uint32_t)st->len;
    b_push(st, s, strlen(s) + 1u);
    return off;
}

static uint32_t enc_slit10(int32_t d) {
    uint32_t k = (uint32_t)d & 0x3FFu;
    return (((k >> 6u) & 0xFu) << 15u) | (((k >> 3u) & 0x7u) << 11u) | ((k & 0x7u) << 4u);
}

static uint32_t enc_mov_st_disp(uint32_t ws, uint32_t wb, int32_t d) {
    return 0x980000u | enc_slit10(d) | (wb << 7u) | ws;
}

static uint32_t enc_mov_ld_disp(uint32_t wb, int32_t d, uint32_t wd) {
    return 0x900000u | enc_slit10(d) | (wd << 7u) | wb;
}

static int emit_crt_obj(const char *path, int main_mode /* 0=i16, 1=i32, 2=sret */) {
    Buf text = {0}, rela = {0}, symtab = {0}, strtab = {0}, shstr = {0};

    /* Symbols:
     * 0: NULL
     * 1: .text.startup (SECTION, sec=1)
     * 2: _start (GLOBAL, FUNC, sec=1)
     * 3: __pir_mcu16_putc (GLOBAL, FUNC, sec=1)
     * 4: __pir_mcu16_exit (GLOBAL, FUNC, sec=1)
     * 5: __pir_setjmp (GLOBAL, FUNC, sec=1)
     * 6: __pir_longjmp (GLOBAL, FUNC, sec=1)
     * 7: main (GLOBAL, UNDEF)
     */
    uint32_t off_start = (uint32_t)text.len;
    /* _start: W14 = 0x7400 (downward data SP), W15 = 0x7400 (upward HW SP) */
    b_iw(&text, 0x200000u | (0x7400u << 4u) | 14u); /* mov #0x7400, w14 */
    b_iw(&text, 0x200000u | (0x7400u << 4u) | 15u); /* mov #0x7400, w15 */
    b_iw(&text, 0x200000u | 0u);                    /* mov #0, w0 (argc=0) */
    b_iw(&text, 0x200000u | 1u);                    /* mov #0, w1 (argv=0) */
    if (main_mode == 2) {
        /* PIR-CC sret i32 main: reserve 4 bytes on W14, pass W0 = W14 */
        b_iw(&text, 0xB10000u | (4u << 4u) | 14u);  /* sub #4, w14 */
        b_iw(&text, 0x780000u | (0u << 7u) | 14u);  /* mov w14, w0 */
    }
    uint32_t call_main_off = (uint32_t)text.len;
    b_iw(&text, 0x020000u);                         /* call main (reloc) */
    b_iw(&text, 0x000000u);
    if (main_mode == 2) {
        b_iw(&text, 0x780010u | (0u << 7u) | 14u);  /* mov [w14], w0 */
    }
    /* Fall straight into __pir_mcu16_exit (exit code already in W0!) */
    uint32_t off_exit = (uint32_t)text.len;
    b_iw(&text, 0x200000u | (MMIO_EXIT_ADDR << 4u) | 6u); /* mov #0x0202, w6 */
    b_iw(&text, 0x784800u | (6u << 7u) | 0u);             /* mov.b w0, [w6] */
    b_iw(&text, 0xDA4000u);                               /* break */

    uint32_t off_putc = (uint32_t)text.len;
    b_iw(&text, 0x200000u | (MMIO_PUTC_ADDR << 4u) | 6u); /* mov #0x0200, w6 */
    b_iw(&text, 0x784800u | (6u << 7u) | 0u);             /* mov.b w0, [w6] */
    b_iw(&text, 0x060000u);                               /* return */

    /* __pir_setjmp(jb in W0): save W8..W15 + return PC ([W15-4], [W15-2]) -> return 0 */
    uint32_t off_setjmp = (uint32_t)text.len;
    b_iw(&text, enc_mov_st_disp(8u,  0u, 0));
    b_iw(&text, enc_mov_st_disp(9u,  0u, 2));
    b_iw(&text, enc_mov_st_disp(10u, 0u, 4));
    b_iw(&text, enc_mov_st_disp(11u, 0u, 6));
    b_iw(&text, enc_mov_st_disp(12u, 0u, 8));
    b_iw(&text, enc_mov_st_disp(13u, 0u, 10));
    b_iw(&text, enc_mov_st_disp(14u, 0u, 12));
    b_iw(&text, enc_mov_st_disp(15u, 0u, 14));
    b_iw(&text, enc_mov_ld_disp(15u, -4, 6u));            /* mov [w15-4], w6 (PC_lo) */
    b_iw(&text, enc_mov_st_disp(6u,  0u, 16));
    b_iw(&text, enc_mov_ld_disp(15u, -2, 6u));            /* mov [w15-2], w6 (PC_hi) */
    b_iw(&text, enc_mov_st_disp(6u,  0u, 18));
    b_iw(&text, 0x200000u | 0u);                          /* mov #0, w0 (i32 lo = 0) */
    b_iw(&text, 0x200000u | 1u);                          /* mov #0, w1 (i32 hi = 0) */
    b_iw(&text, 0x060000u);                               /* return */

    /* __pir_longjmp(jb in W0, val in W1:W2): restore W8..W15 + return PC -> return i32 (val ? val : 1) in W0:W1 */
    uint32_t off_longjmp = (uint32_t)text.len;
    b_iw(&text, enc_mov_ld_disp(0u, 0,  8u));
    b_iw(&text, enc_mov_ld_disp(0u, 2,  9u));
    b_iw(&text, enc_mov_ld_disp(0u, 4,  10u));
    b_iw(&text, enc_mov_ld_disp(0u, 6,  11u));
    b_iw(&text, enc_mov_ld_disp(0u, 8,  12u));
    b_iw(&text, enc_mov_ld_disp(0u, 10, 13u));
    b_iw(&text, enc_mov_ld_disp(0u, 12, 14u));
    b_iw(&text, enc_mov_ld_disp(0u, 14, 15u));
    b_iw(&text, enc_mov_ld_disp(0u, 16, 6u));             /* PC_lo */
    b_iw(&text, enc_mov_st_disp(6u, 15u, -4));
    b_iw(&text, enc_mov_ld_disp(0u, 18, 6u));             /* PC_hi */
    b_iw(&text, enc_mov_st_disp(6u, 15u, -2));
    b_iw(&text, 0x780000u | (0u << 7u) | 1u);             /* mov w1, w0 (lo) */
    b_iw(&text, 0x780000u | (1u << 7u) | 2u);             /* mov w2, w1 (hi) */
    b_iw(&text, 0x700000u | (0u << 15u) | (6u << 7u) | 1u); /* ior w0, w1, w6 */
    b_iw(&text, 0x3A0001u);                               /* bra nz, +1 (skip mov #1, w0) */
    b_iw(&text, 0x200010u | 0u);                          /* mov #1, w0 */
    b_iw(&text, 0x060000u);                               /* return */

    /* Relocation for call main (sym 7) */
    b_u32(&rela, call_main_off);
    b_u32(&rela, (7u << 8u) | R_DSPIC_CALL23);
    b_u32(&rela, 0u);

    /* Build symtab (ELF32, 16B/sym) */
    uint32_t s_start   = b_str(&strtab, "_start");
    uint32_t s_putc    = b_str(&strtab, "__pir_mcu16_putc");
    uint32_t s_exit    = b_str(&strtab, "__pir_mcu16_exit");
    uint32_t s_setjmp  = b_str(&strtab, "__pir_setjmp");
    uint32_t s_longjmp = b_str(&strtab, "__pir_longjmp");
    uint32_t s_main    = b_str(&strtab, "main");

    struct { uint32_t nm, val, sz; uint8_t info; uint16_t shndx; } syms[8] = {
        { 0u,        0u,          0u, 0x00u, 0u },
        { 0u,        0u,          0u, 0x03u, 1u }, /* LOCAL SECTION .text.startup */
        { s_start,   off_start,   off_exit - off_start,     0x12u, 1u },
        { s_putc,    off_putc,    off_setjmp - off_putc,    0x12u, 1u },
        { s_exit,    off_exit,    off_putc - off_exit,      0x12u, 1u },
        { s_setjmp,  off_setjmp,  off_longjmp - off_setjmp, 0x12u, 1u },
        { s_longjmp, off_longjmp, (uint32_t)text.len - off_longjmp, 0x12u, 1u },
        { s_main,    0u,          0u, 0x10u, 0u }
    };
    for (int i = 0; i < 8; ++i) {
        b_u32(&symtab, syms[i].nm);
        b_u32(&symtab, syms[i].val);
        b_u32(&symtab, syms[i].sz);
        uint8_t io[2] = { syms[i].info, 0u };
        b_push(&symtab, io, 2u);
        b_u16(&symtab, syms[i].shndx);
    }

    uint32_t sh_text  = b_str(&shstr, ".text.startup");
    uint32_t sh_rela  = b_str(&shstr, ".rela.text.startup");
    uint32_t sh_sym   = b_str(&shstr, ".symtab");
    uint32_t sh_str   = b_str(&shstr, ".strtab");
    uint32_t sh_shstr = b_str(&shstr, ".shstrtab");

    /* Assemble ELF32 relocatable file (6 sections: NULL, .text.startup, .rela, .symtab, .strtab, .shstrtab) */
    uint32_t o_text  = 52u;
    uint32_t o_rela  = o_text  + (uint32_t)text.len;
    uint32_t o_sym   = o_rela  + (uint32_t)rela.len;
    uint32_t o_str   = o_sym   + (uint32_t)symtab.len;
    uint32_t o_shstr = o_str   + (uint32_t)strtab.len;
    uint32_t o_shdr  = (o_shstr + (uint32_t)shstr.len + 3u) & ~3u;

    Buf elf = {0};
    uint8_t ident[16] = { 0x7Fu, 'E', 'L', 'F', 1u, 1u, 1u, 0u, 0,0,0,0,0,0,0,0 };
    b_push(&elf, ident, 16u);
    b_u16(&elf, 1u);         /* ET_REL */
    b_u16(&elf, EM_DSPIC);   /* e_machine = 118 */
    b_u32(&elf, 1u);         /* EV_CURRENT */
    b_u32(&elf, 0u);         /* e_entry */
    b_u32(&elf, 0u);         /* e_phoff */
    b_u32(&elf, o_shdr);     /* e_shoff */
    b_u32(&elf, 0u);         /* e_flags */
    b_u16(&elf, 52u);        /* e_ehsize */
    b_u16(&elf, 0u);         /* e_phentsize */
    b_u16(&elf, 0u);         /* e_phnum */
    b_u16(&elf, 40u);        /* e_shentsize */
    b_u16(&elf, 6u);         /* e_shnum */
    b_u16(&elf, 5u);         /* e_shstrndx */

    b_push(&elf, text.data, text.len);
    b_push(&elf, rela.data, rela.len);
    b_push(&elf, symtab.data, symtab.len);
    b_push(&elf, strtab.data, strtab.len);
    b_push(&elf, shstr.data, shstr.len);
    while (elf.len < o_shdr) { uint8_t z = 0u; b_push(&elf, &z, 1u); }

    struct { uint32_t nm, ty, fl, ad, of, sz, lk, in, al, es; } shs[6] = {
        { 0u,       0u, 0u, 0u, 0u,      0u,                  0u, 0u, 0u, 0u  },
        { sh_text,  1u, 6u, 0u, o_text,  (uint32_t)text.len,  0u, 0u, 4u, 0u  },
        { sh_rela,  4u, 0u, 0u, o_rela,  (uint32_t)rela.len,  3u, 1u, 4u, 12u },
        { sh_sym,   2u, 0u, 0u, o_sym,   (uint32_t)symtab.len,4u, 2u, 4u, 16u },
        { sh_str,   3u, 0u, 0u, o_str,   (uint32_t)strtab.len,0u, 0u, 1u, 0u  },
        { sh_shstr, 3u, 0u, 0u, o_shstr, (uint32_t)shstr.len, 0u, 0u, 1u, 0u  },
    };
    for (int i = 0; i < 6; ++i) {
        b_u32(&elf, shs[i].nm); b_u32(&elf, shs[i].ty); b_u32(&elf, shs[i].fl);
        b_u32(&elf, shs[i].ad); b_u32(&elf, shs[i].of); b_u32(&elf, shs[i].sz);
        b_u32(&elf, shs[i].lk); b_u32(&elf, shs[i].in); b_u32(&elf, shs[i].al);
        b_u32(&elf, shs[i].es);
    }

    FILE *fp = fopen(path, "wb");
    if (!fp) { perror("fopen"); return 1; }
    fwrite(elf.data, 1u, elf.len, fp);
    fclose(fp);
    free(text.data); free(rela.data); free(symtab.data);
    free(strtab.data); free(shstr.data); free(elf.data);
    return 0;
}

/* =========================================================================
 * Exact Microchip PIC24 24-bit CPU Simulator
 * ========================================================================= */

typedef struct {
    uint32_t prog[PROG_MAX_WORDS]; /* 24-bit instruction words indexed by PC >> 1 */
    uint8_t  mem[65536];           /* 64 KiB Data space (SFRs + SRAM + PSV .rodata) */
    uint16_t w[16];                /* W0..W15 */
    uint32_t pc;                   /* Even byte-PC (increments by 2 per instruction word) */
    bool     fl_c, fl_z, fl_ov, fl_n;
    uint32_t rep_cnt;              /* Remaining REPEAT iterations (0 = none) */
    bool     has_exit;
    int      exit_code;
} Pic24Cpu;

static uint8_t mem_r8(Pic24Cpu *c, uint16_t addr) {
    if (addr < 32u) {
        uint16_t v = c->w[addr >> 1u];
        return (addr & 1u) ? (uint8_t)(v >> 8u) : (uint8_t)(v & 0xFFu);
    }
    return c->mem[addr];
}

static uint16_t mem_r16(Pic24Cpu *c, uint16_t addr) {
    if (addr < 32u) return c->w[addr >> 1u];
    return (uint16_t)((uint16_t)c->mem[addr] | ((uint16_t)c->mem[(uint16_t)(addr + 1u)] << 8u));
}

static void mem_w8(Pic24Cpu *c, uint16_t addr, uint8_t val) {
    if (addr == MMIO_PUTC_ADDR) {
        fputc((int)val, stdout);
        fflush(stdout);
        return;
    }
    if (addr == MMIO_EXIT_ADDR) {
        c->has_exit  = true;
        c->exit_code = (int)val;
        return;
    }
    if (addr < 32u) {
        uint32_t idx = addr >> 1u;
        if (addr & 1u) c->w[idx] = (uint16_t)((c->w[idx] & 0x00FFu) | ((uint32_t)val << 8u));
        else           c->w[idx] = (uint16_t)((c->w[idx] & 0xFF00u) | (uint16_t)val);
        return;
    }
    c->mem[addr] = val;
}

static void mem_w16(Pic24Cpu *c, uint16_t addr, uint16_t val) {
    if (addr == MMIO_PUTC_ADDR) { mem_w8(c, addr, (uint8_t)(val & 0xFFu)); return; }
    if (addr == MMIO_EXIT_ADDR) { mem_w8(c, addr, (uint8_t)(val & 0xFFu)); return; }
    if (addr < 32u) { c->w[addr >> 1u] = val; return; }
    c->mem[addr] = (uint8_t)(val & 0xFFu);
    c->mem[(uint16_t)(addr + 1u)] = (uint8_t)((val >> 8u) & 0xFFu);
}

static uint16_t read_src_mode(Pic24Cpu *c, uint32_t mode, uint32_t r, bool byte_op) {
    uint16_t step = byte_op ? 1u : 2u;
    uint16_t addr;
    switch (mode) {
        case 0u: return byte_op ? (uint16_t)(c->w[r] & 0xFFu) : c->w[r];
        case 1u: addr = c->w[r]; break;
        case 2u: addr = c->w[r]; c->w[r] = (uint16_t)(c->w[r] - step); break;
        case 3u: addr = c->w[r]; c->w[r] = (uint16_t)(c->w[r] + step); break;
        case 4u: c->w[r] = (uint16_t)(c->w[r] - step); addr = c->w[r]; break;
        case 5u: c->w[r] = (uint16_t)(c->w[r] + step); addr = c->w[r]; break;
        default: return 0u;
    }
    return byte_op ? (uint16_t)mem_r8(c, addr) : mem_r16(c, addr);
}

static void write_dst_mode(Pic24Cpu *c, uint32_t mode, uint32_t r, uint16_t val, bool byte_op) {
    uint16_t step = byte_op ? 1u : 2u;
    uint16_t addr;
    switch (mode) {
        case 0u:
            if (byte_op) c->w[r] = (uint16_t)((c->w[r] & 0xFF00u) | (val & 0xFFu));
            else         c->w[r] = val;
            return;
        case 1u: addr = c->w[r]; break;
        case 2u: addr = c->w[r]; c->w[r] = (uint16_t)(c->w[r] - step); break;
        case 3u: addr = c->w[r]; c->w[r] = (uint16_t)(c->w[r] + step); break;
        case 4u: c->w[r] = (uint16_t)(c->w[r] - step); addr = c->w[r]; break;
        case 5u: c->w[r] = (uint16_t)(c->w[r] + step); addr = c->w[r]; break;
        default: return;
    }
    if (byte_op) mem_w8(c, addr, (uint8_t)(val & 0xFFu));
    else         mem_w16(c, addr, val);
}

static void set_nz(Pic24Cpu *c, uint16_t res, bool byte_op) {
    if (byte_op) {
        uint8_t r = (uint8_t)(res & 0xFFu);
        c->fl_z = (r == 0u);
        c->fl_n = (r & 0x80u) != 0u;
    } else {
        c->fl_z = (res == 0u);
        c->fl_n = (res & 0x8000u) != 0u;
    }
}

static uint16_t do_add(Pic24Cpu *c, uint16_t a, uint16_t b, uint16_t cin, bool byte_op) {
    if (byte_op) {
        uint32_t ua = a & 0xFFu, ub = b & 0xFFu;
        uint32_t s = ua + ub + cin;
        uint8_t r = (uint8_t)(s & 0xFFu);
        c->fl_c  = (s > 0xFFu);
        c->fl_ov = (((~(ua ^ ub)) & (ua ^ r)) & 0x80u) != 0u;
        set_nz(c, r, true);
        return r;
    }
    uint32_t s = (uint32_t)a + (uint32_t)b + cin;
    uint16_t r = (uint16_t)(s & 0xFFFFu);
    c->fl_c  = (s > 0xFFFFu);
    c->fl_ov = (((~(a ^ b)) & (a ^ r)) & 0x8000u) != 0u;
    set_nz(c, r, false);
    return r;
}

static uint16_t do_sub(Pic24Cpu *c, uint16_t a, uint16_t b, uint16_t borrow, bool byte_op) {
    /* PIC24 SUB: C=1 when NO borrow (a >= b + borrow). */
    if (byte_op) {
        uint32_t ua = a & 0xFFu, ub = b & 0xFFu;
        uint32_t d = (ua - ub - borrow) & 0xFFu;
        c->fl_c  = (ua >= ub + borrow);
        c->fl_ov = (((ua ^ ub) & (ua ^ d)) & 0x80u) != 0u;
        set_nz(c, (uint16_t)d, true);
        return (uint16_t)d;
    }
    uint32_t d = ((uint32_t)a - (uint32_t)b - borrow) & 0xFFFFu;
    c->fl_c  = ((uint32_t)a >= (uint32_t)b + borrow);
    c->fl_ov = (((a ^ b) & (a ^ (uint16_t)d)) & 0x8000u) != 0u;
    set_nz(c, (uint16_t)d, false);
    return (uint16_t)d;
}

static bool eval_cc(const Pic24Cpu *c, uint32_t cc) {
    switch (cc) {
        case 0x0u: return c->fl_ov;
        case 0x1u: return c->fl_c;
        case 0x2u: return c->fl_z;
        case 0x3u: return c->fl_n;
        case 0x4u: return c->fl_z || (c->fl_n != c->fl_ov);
        case 0x5u: return (c->fl_n != c->fl_ov);
        case 0x6u: return !c->fl_c || c->fl_z;
        case 0x7u: return true;
        case 0x8u: return !c->fl_ov;
        case 0x9u: return !c->fl_c;
        case 0xAu: return !c->fl_z;
        case 0xBu: return !c->fl_n;
        case 0xCu: return !c->fl_z && (c->fl_n == c->fl_ov);
        case 0xDu: return (c->fl_n == c->fl_ov);
        case 0xEu: return c->fl_c && !c->fl_z;
        default:   return false;
    }
}

static int32_t decode_slit10(uint32_t iw) {
    uint32_t k = (((iw >> 15u) & 0xFu) << 6u) | (((iw >> 11u) & 0x7u) << 3u) | ((iw >> 4u) & 0x7u);
    if (k & 0x200u) return (int32_t)(k | ~0x3FFu);
    return (int32_t)k;
}

static int run_elf(const char *path, uint64_t max_steps) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { perror("fopen"); return 1; }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1u, (size_t)fsz, fp) != (size_t)fsz) { fclose(fp); free(raw); return 1; }
    fclose(fp);

    if (fsz < 52 || memcmp(raw, "\x7f" "ELF", 4) != 0 || rd16(raw + 18u) != EM_DSPIC) {
        fprintf(stderr, "pic24_sim: not an EM_DSPIC ELF32 file: %s\n", path);
        free(raw);
        return 1;
    }

    Pic24Cpu *c = (Pic24Cpu *)calloc(1u, sizeof(Pic24Cpu));
    if (!c) abort();

    uint32_t e_entry = rd32(raw + 24u);
    uint32_t e_phoff = rd32(raw + 28u);
    uint16_t e_phent = rd16(raw + 42u);
    uint16_t e_phnum = rd16(raw + 44u);

    for (uint16_t i = 0u; i < e_phnum; ++i) {
        const uint8_t *ph = raw + e_phoff + (uint32_t)i * e_phent;
        if (rd32(ph) != 1u) continue; /* PT_LOAD */
        uint32_t p_off   = rd32(ph + 4u);
        uint32_t p_vaddr = rd32(ph + 8u);
        uint32_t p_filesz = rd32(ph + 16u);
        if (p_vaddr < 0x800000u) {
            /* Program flash: 4 ELF bytes per 24-bit word at PC = VMA >> 1 */
            uint32_t widx = p_vaddr >> 2u;
            for (uint32_t k = 0u; k + 4u <= p_filesz && widx < PROG_MAX_WORDS; k += 4u, ++widx) {
                c->prog[widx] = rd32(raw + p_off + k) & 0x00FFFFFFu;
            }
        } else {
            /* Data SRAM / PSV Flash: mapped at VMA & 0xFFFF */
            for (uint32_t k = 0u; k < p_filesz; ++k) {
                c->mem[(uint16_t)((p_vaddr + k) & 0xFFFFu)] = raw[p_off + k];
            }
        }
    }
    free(raw);

    c->pc = e_entry >> 1u;

    for (uint64_t step = 0u; step < max_steps; ++step) {
        if ((c->pc >> 1u) >= PROG_MAX_WORDS) {
            fprintf(stderr, "pic24_sim: PC out of bounds 0x%x\n", c->pc);
            free(c);
            return 139;
        }
        uint32_t iw = c->prog[c->pc >> 1u];
        uint32_t next_pc = c->pc + 2u;
        uint32_t op8 = (iw >> 16u) & 0xFFu;
        uint32_t op4 = (iw >> 20u) & 0xFu;

        if (iw == 0x000000u) {
            /* NOP */
        } else if (iw == 0xDA4000u) {
            /* BREAK */
            int rc = c->has_exit ? c->exit_code : 132;
            free(c);
            return rc;
        } else if (op8 == 0x06u) {
            /* RETURN */
            c->w[15] = (uint16_t)(c->w[15] - 2u);
            uint16_t hi = mem_r16(c, c->w[15]);
            c->w[15] = (uint16_t)(c->w[15] - 2u);
            uint16_t lo = mem_r16(c, c->w[15]);
            next_pc = ((uint32_t)(hi & 0x7Fu) << 16u) | lo;
        } else if (op8 == 0x01u) {
            /* CALL Wn */
            uint32_t wn = iw & 15u;
            uint32_t tgt = c->w[wn] & 0xFFFEu;
            mem_w16(c, c->w[15], (uint16_t)(next_pc & 0xFFFFu));
            c->w[15] = (uint16_t)(c->w[15] + 2u);
            mem_w16(c, c->w[15], (uint16_t)((next_pc >> 16u) & 0x7Fu));
            c->w[15] = (uint16_t)(c->w[15] + 2u);
            next_pc = tgt;
        } else if (op8 == 0x02u || op8 == 0x04u) {
            /* CALL addr23 / GOTO addr23 (2-word instruction) */
            uint32_t w1 = c->prog[(c->pc >> 1u) + 1u];
            uint32_t tgt = (iw & 0xFFFEu) | ((w1 & 0x7Fu) << 16u);
            uint32_t ret_pc = c->pc + 4u;
            if (op8 == 0x02u) {
                mem_w16(c, c->w[15], (uint16_t)(ret_pc & 0xFFFFu));
                c->w[15] = (uint16_t)(c->w[15] + 2u);
                mem_w16(c, c->w[15], (uint16_t)((ret_pc >> 16u) & 0x7Fu));
                c->w[15] = (uint16_t)(c->w[15] + 2u);
            }
            next_pc = tgt;
        } else if (op8 == 0x07u) {
            /* RCALL disp16 */
            int32_t d = (int16_t)(iw & 0xFFFFu);
            mem_w16(c, c->w[15], (uint16_t)(next_pc & 0xFFFFu));
            c->w[15] = (uint16_t)(c->w[15] + 2u);
            mem_w16(c, c->w[15], (uint16_t)((next_pc >> 16u) & 0x7Fu));
            c->w[15] = (uint16_t)(c->w[15] + 2u);
            next_pc = (uint32_t)((int32_t)next_pc + d * 2);
        } else if (op8 == 0x09u) {
            /* REPEAT #lit14 */
            c->rep_cnt = iw & 0x3FFFu;
        } else if (op8 == 0x0Cu) {
            /* BRA Wn */
            int32_t d = (int16_t)c->w[iw & 15u];
            next_pc = (uint32_t)((int32_t)next_pc + d * 2);
        } else if (op4 == 0x2u) {
            /* MOV #lit16, Wd */
            c->w[iw & 15u] = (uint16_t)((iw >> 4u) & 0xFFFFu);
        } else if (op4 == 0x3u) {
            /* BRA cc, disp16 */
            uint32_t cc = (iw >> 16u) & 15u;
            int32_t d = (int16_t)(iw & 0xFFFFu);
            if (eval_cc(c, cc)) {
                next_pc = (uint32_t)((int32_t)next_pc + d * 2);
            }
        } else if (op4 >= 0x4u && op4 <= 0x7u && op8 != 0x78u) {
            /* 3-op ALU: ADD, ADDC, SUB, SUBB, AND, XOR, IOR */
            uint32_t kind = (iw >> 19u) & 7u; /* 0=ADD,1=ADDC,2=SUB,3=SUBB,4=AND,5=XOR,6=IOR */
            uint32_t wb   = (iw >> 15u) & 15u;
            bool     b8   = (iw & 0x004000u) != 0u;
            uint32_t qqq  = (iw >> 11u) & 7u;
            uint32_t wd   = (iw >> 7u) & 15u;
            uint16_t a    = b8 ? (uint16_t)(c->w[wb] & 0xFFu) : c->w[wb];
            uint16_t b;
            if ((iw & 0x60u) == 0x60u) {
                b = (uint16_t)(iw & 31u);
            } else {
                b = read_src_mode(c, (iw >> 4u) & 7u, iw & 15u, b8);
            }
            uint16_t r = 0u;
            switch (kind) {
                case 0u: r = do_add(c, a, b, 0u, b8); break;
                case 1u: r = do_add(c, a, b, c->fl_c ? 1u : 0u, b8); break;
                case 2u: r = do_sub(c, a, b, 0u, b8); break;
                case 3u: r = do_sub(c, a, b, c->fl_c ? 0u : 1u, b8); break;
                case 4u: r = a & b; set_nz(c, r, b8); break;
                case 5u: r = a ^ b; set_nz(c, r, b8); break;
                case 6u: r = a | b; set_nz(c, r, b8); break;
                default: break;
            }
            write_dst_mode(c, qqq, wd, r, b8);
        } else if (op8 == 0x78u) {
            /* MOV[.B] general (incl. PUSH/POP) */
            bool b8      = (iw & 0x004000u) != 0u;
            uint32_t qqq = (iw >> 11u) & 7u;
            uint32_t wd  = (iw >> 7u) & 15u;
            uint32_t ppp = (iw >> 4u) & 7u;
            uint32_t ws  = iw & 15u;
            uint16_t v   = read_src_mode(c, ppp, ws, b8);
            write_dst_mode(c, qqq, wd, v, b8);
        } else if (op4 == 0x9u) {
            /* MOV[.B] [Ws+Slit10], Wd (bit19=0) / MOV[.B] Ws, [Wd+Slit10] (bit19=1) */
            bool is_st = (iw & 0x080000u) != 0u;
            bool b8    = (iw & 0x004000u) != 0u;
            int32_t d  = decode_slit10(iw);
            uint32_t wd = (iw >> 7u) & 15u;
            uint32_t ws = iw & 15u;
            if (!is_st) {
                uint16_t addr = (uint16_t)(c->w[ws] + (uint16_t)d);
                if (b8) c->w[wd] = (uint16_t)((c->w[wd] & 0xFF00u) | mem_r8(c, addr));
                else    c->w[wd] = mem_r16(c, addr);
            } else {
                uint16_t addr = (uint16_t)(c->w[wd] + (uint16_t)d);
                if (b8) mem_w8(c, addr, (uint8_t)(c->w[ws] & 0xFFu));
                else    mem_w16(c, addr, c->w[ws]);
            }
        } else if (op8 >= 0xB0u && op8 <= 0xB3u) {
            /* 2-op #lit10 ALU */
            uint32_t sub = (iw >> 15u) & 7u;
            bool     b8  = (iw & 0x004000u) != 0u;
            uint16_t imm = (uint16_t)((iw >> 4u) & 0x3FFu);
            uint32_t wd  = iw & 15u;
            uint16_t a   = b8 ? (uint16_t)(c->w[wd] & 0xFFu) : c->w[wd];
            uint16_t r   = 0u;
            switch (sub) {
                case 0u: r = do_add(c, a, imm, 0u, b8); break;
                case 1u: r = do_add(c, a, imm, c->fl_c ? 1u : 0u, b8); break;
                case 2u: r = do_sub(c, a, imm, 0u, b8); break;
                case 3u: r = do_sub(c, a, imm, c->fl_c ? 0u : 1u, b8); break;
                case 4u: r = a & imm; set_nz(c, r, b8); break;
                case 5u: r = a ^ imm; set_nz(c, r, b8); break;
                case 6u: r = a | imm; set_nz(c, r, b8); break;
                default: break;
            }
            write_dst_mode(c, 0u, wd, r, b8);
        } else if (op8 >= 0xB8u && op8 <= 0xBDu) {
            /* MUL.UU / MUL.SS / MUL.SU / MUL.US */
            uint32_t wb  = (iw >> 15u) & 15u;
            bool     sb  = (iw & 0x004000u) != 0u;
            bool     ss  = (iw & 0x002000u) != 0u;
            uint32_t wd  = (iw >> 7u) & 14u;
            uint16_t av  = c->w[wb];
            uint16_t bv  = ((iw & 0x60u) == 0x60u) ? (uint16_t)(iw & 31u)
                                                   : read_src_mode(c, (iw >> 4u) & 7u, iw & 15u, false);
            int64_t a64  = sb ? (int64_t)(int16_t)av : (int64_t)av;
            int64_t b64  = ss ? (int64_t)(int16_t)bv : (int64_t)bv;
            uint32_t p   = (uint32_t)(a64 * b64);
            c->w[wd]      = (uint16_t)(p & 0xFFFFu);
            c->w[wd + 1u] = (uint16_t)((p >> 16u) & 0xFFFFu);
        } else if (op8 == 0xBEu) {
            /* MOV.D (PUSH.D / POP.D) */
            bool is_push = (iw & 0x008000u) != 0u;
            if (is_push) {
                uint32_t ws = iw & 14u;
                mem_w16(c, c->w[15], c->w[ws]);
                c->w[15] = (uint16_t)(c->w[15] + 2u);
                mem_w16(c, c->w[15], c->w[ws + 1u]);
                c->w[15] = (uint16_t)(c->w[15] + 2u);
            } else {
                uint32_t wd = (iw >> 7u) & 14u;
                c->w[15] = (uint16_t)(c->w[15] - 2u);
                c->w[wd + 1u] = mem_r16(c, c->w[15]);
                c->w[15] = (uint16_t)(c->w[15] - 2u);
                c->w[wd] = mem_r16(c, c->w[15]);
            }
        } else if (op8 == 0xCFu) {
            /* FF1L (bit15=0) / FF1R (bit15=1) */
            bool from_r = (iw & 0x008000u) != 0u;
            uint32_t wd = (iw >> 7u) & 15u;
            uint16_t v  = c->w[iw & 15u];
            if (v == 0u) {
                c->w[wd] = 0u;
                c->fl_c  = true;
            } else {
                c->fl_c = false;
                uint16_t pos = 0u;
                if (!from_r) {
                    for (uint16_t bit = 15u; ; --bit) {
                        if (v & (1u << bit)) { pos = (uint16_t)(16u - bit); break; }
                        if (bit == 0u) break;
                    }
                } else {
                    for (uint16_t bit = 0u; bit < 16u; ++bit) {
                        if (v & (1u << bit)) { pos = (uint16_t)(bit + 1u); break; }
                    }
                }
                c->w[wd] = pos;
            }
        } else if (op8 == 0xD8u) {
            /* DIV.U / DIV.S (with REPEAT #17 -> complete in one atomic step!) */
            bool is_s   = (iw & 0x000800u) != 0u;
            uint32_t wm = (iw >> 7u) & 15u;
            uint32_t wn = iw & 15u;
            uint16_t dv = c->w[wn];
            if (dv == 0u) {
                c->w[0] = 0xFFFFu;
                c->w[1] = c->w[wm];
            } else if (is_s) {
                int16_t a = (int16_t)c->w[wm], b = (int16_t)dv;
                if (a == INT16_MIN && b == -1) {
                    c->w[0] = (uint16_t)INT16_MIN;
                    c->w[1] = 0u;
                } else {
                    c->w[0] = (uint16_t)(int16_t)(a / b);
                    c->w[1] = (uint16_t)(int16_t)(a % b);
                }
            } else {
                c->w[0] = (uint16_t)(c->w[wm] / dv);
                c->w[1] = (uint16_t)(c->w[wm] % dv);
            }
            c->rep_cnt = 0u;
        } else if (op8 == 0xDDu) {
            /* SL Wb, Wns/#lit4, Wd */
            bool is_imm = (iw & 0x008000u) != 0u;
            uint32_t wb = (iw >> 11u) & 15u;
            uint32_t wd = (iw >> 7u) & 15u;
            uint32_t sh = is_imm ? (iw & 15u) : (c->w[iw & 15u] & 15u);
            uint16_t r  = (uint16_t)(c->w[wb] << sh);
            c->w[wd]    = r;
            set_nz(c, r, false);
        } else if (op8 == 0xDEu) {
            /* LSR (bit15=0) / ASR (bit15=1) Wb, Wns/#lit4, Wd */
            bool is_asr = (iw & 0x008000u) != 0u;
            bool is_imm = (iw & 0x000040u) != 0u;
            uint32_t wb = (iw >> 11u) & 15u;
            uint32_t wd = (iw >> 7u) & 15u;
            uint32_t sh = is_imm ? (iw & 15u) : (c->w[iw & 15u] & 15u);
            uint16_t r;
            if (is_asr) {
                int32_t sv = (int16_t)c->w[wb];
                r = (uint16_t)(sv >> sh);
            } else {
                r = (uint16_t)(c->w[wb] >> sh);
            }
            c->w[wd] = r;
            set_nz(c, r, false);
        } else if (op8 == 0xE0u) {
            /* CP0[.B] Ws */
            bool b8 = (iw & 0x004000u) != 0u;
            uint16_t v = read_src_mode(c, (iw >> 4u) & 7u, iw & 15u, b8);
            (void)do_sub(c, v, 0u, 0u, b8);
        } else if (op8 == 0xE1u) {
            /* CP[.B] Wb, Ws/#lit5 */
            uint32_t wb = (iw >> 11u) & 15u;
            bool     b8 = (iw & 0x000400u) != 0u;
            uint16_t a  = b8 ? (uint16_t)(c->w[wb] & 0xFFu) : c->w[wb];
            uint16_t b  = ((iw & 0x60u) == 0x60u) ? (uint16_t)(iw & 31u)
                                                  : read_src_mode(c, (iw >> 4u) & 7u, iw & 15u, b8);
            (void)do_sub(c, a, b, 0u, b8);
        } else if (op8 >= 0xEBu && op8 <= 0xEDu) {
            /* COM, NEG, INC, INC2, DEC, DEC2 */
            bool is_hi   = (iw & 0x008000u) != 0u;
            bool b8      = (iw & 0x004000u) != 0u;
            uint32_t qqq = (iw >> 11u) & 7u;
            uint32_t wd  = (iw >> 7u) & 15u;
            uint16_t v   = read_src_mode(c, (iw >> 4u) & 7u, iw & 15u, b8);
            uint16_t r   = 0u;
            if (op8 == 0xEBu) {
                if (!is_hi) { r = (uint16_t)(~v); set_nz(c, r, b8); }
                else        { r = do_sub(c, 0u, v, 0u, b8); }
            } else if (op8 == 0xECu) {
                r = do_add(c, v, is_hi ? 2u : 1u, 0u, b8);
            } else {
                r = do_sub(c, v, is_hi ? 2u : 1u, 0u, b8);
            }
            write_dst_mode(c, qqq, wd, r, b8);
        } else if (op8 == 0xFBu) {
            /* SE (bit15=0) / ZE (bit15=1) */
            bool is_ze  = (iw & 0x008000u) != 0u;
            uint32_t wd = (iw >> 7u) & 15u;
            uint8_t  bv = (uint8_t)(c->w[iw & 15u] & 0xFFu);
            uint16_t r  = is_ze ? (uint16_t)bv : (uint16_t)(int16_t)(int8_t)bv;
            c->w[wd] = r;
            set_nz(c, r, false);
        } else if (op8 == 0xFCu) {
            /* DISI #lit14 (interrupts already atomic in single-threaded sim) */
        } else if (op8 == 0xFDu) {
            /* SWAP (bit15=0) / EXCH (bit15=1) */
            bool is_exch = (iw & 0x008000u) != 0u;
            uint32_t ws  = iw & 15u;
            if (!is_exch) {
                uint16_t v = c->w[ws];
                c->w[ws] = (uint16_t)(((v & 0xFFu) << 8u) | (v >> 8u));
            } else {
                uint32_t wd = (iw >> 7u) & 15u;
                uint16_t t  = c->w[ws];
                c->w[ws] = c->w[wd];
                c->w[wd] = t;
            }
        } else {
            fprintf(stderr, "pic24_sim: illegal instruction 0x%06x at PC=0x%x\n", iw, c->pc);
            free(c);
            return 132;
        }

        c->pc = next_pc;
    }

    fprintf(stderr, "pic24_sim: step limit exceeded (%llu)\n", (unsigned long long)max_steps);
    free(c);
    return 124;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--emit-crt") == 0) {
        int mode = 0;
        const char *out = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--i16") == 0)       mode = 0;
            else if (strcmp(argv[i], "--i32") == 0)  mode = 1;
            else if (strcmp(argv[i], "--sret") == 0) mode = 2;
            else out = argv[i];
        }
        if (!out) { fprintf(stderr, "usage: pic24_sim --emit-crt [--i16|--i32|--sret] <out.o>\n"); return 2; }
        return emit_crt_obj(out, mode);
    }

    uint64_t max_steps = 80000000ULL;
    const char *elf = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc) {
            max_steps = strtoull(argv[++i], NULL, 10);
        } else {
            elf = argv[i];
        }
    }
    if (!elf) { fprintf(stderr, "usage: pic24_sim [--max-steps N] <prog.elf>\n"); return 2; }
    return run_elf(elf, max_steps);
}
