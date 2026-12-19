/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Intel 8086 Real Mode (EM_386 / EF_I8086_REAL = 0x0001) Tool:
 *   1. --emit-crt [--i16 | --i32 | --sret] <out.o>
 *        Emits standalone EM_386 / EF_I8086_REAL SHT_RELA ELF32 CRT object
 *        (_start, __pir_mcu16_putc, __pir_mcu16_exit, __pir_setjmp, __pir_longjmp).
 *   2. --elf2floppy <prog.elf> <out.img>
 *        Validates strictly authentic Intel 8086 opcodes in .text (rejects any
 *        186/286/386+ opcode: 0x0F, 0x60..0x6F, 0xC0/C1/C8/C9, 0xD6, 0xF1),
 *        and packs a 1.44 MB Real Mode bootable floppy image whose BIOS INT 13h
 *        loader loads the 64 KiB flat image into segment 0x1000, zeroes .bss,
 *        sets DS=ES=SS=0x1000, SP=0xFFFE, and far-jumps to 0x1000:_start.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EM_386          3u
#define EF_I8086_REAL   0x0001u
#define R_386_16        20u
#define R_386_PC16      21u

#define FLOPPY_SIZE     (1440u * 1024u)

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
 * Dynamic Byte Buffer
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

static void b_u8(Buf *b, uint8_t v)   { b_push(b, &v, 1u); }
static void b_u16(Buf *b, uint16_t v) { uint8_t t[2]; wr16(t, v); b_push(b, t, 2u); }
static void b_u32(Buf *b, uint32_t v) { uint8_t t[4]; wr32(t, v); b_push(b, t, 4u); }

static uint32_t b_str(Buf *st, const char *s) {
    if (st->len == 0u) b_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    b_push(st, s, strlen(s) + 1u);
    return off;
}

/* =========================================================================
 * Strict Authentic Intel 8086 Real Mode CRT Emitter (EM_386 / EF_I8086_REAL)
 * ========================================================================= */

static int emit_crt_obj(const char *path, int main_mode /* 0=i16, 1=i32, 2=sret */) {
    Buf text = {0}, rela = {0}, symtab = {0}, strtab = {0}, shstr = {0};

    /* _start */
    uint32_t off_start = (uint32_t)text.len;
    b_u8(&text, 0xBCu); b_u16(&text, 0xFFFEu); /* mov sp, 0xFFFE */
    b_u8(&text, 0x31u); b_u8(&text, 0xEDu);    /* xor bp, bp */
    b_u8(&text, 0x31u); b_u8(&text, 0xC0u);    /* xor ax, ax (argc = 0) */
    b_u8(&text, 0x31u); b_u8(&text, 0xD2u);    /* xor dx, dx (argv = 0) */
    if (main_mode == 2) {
        /* PIR-CC sret i32 main: reserve 4 bytes on stack, pass sret ptr in AX */
        b_u8(&text, 0x83u); b_u8(&text, 0xECu); b_u8(&text, 0x04u); /* sub sp, 4 */
        b_u8(&text, 0x89u); b_u8(&text, 0xE0u);                     /* mov ax, sp */
    }
    b_u8(&text, 0xE8u);                        /* call rel16 main */
    uint32_t call_main_off = (uint32_t)text.len;
    b_u16(&text, 0u);
    if (main_mode == 2) {
        b_u8(&text, 0x58u);                    /* pop ax (low 16 bits of i32 exit code) */
    }
    /* Fall straight into __pir_mcu16_exit (exit code in AL) */
    uint32_t off_exit = (uint32_t)text.len;
    b_u8(&text, 0xE6u); b_u8(&text, 0xEAu);    /* out 0xEA, al (exact 8-bit exit code) */
    b_u8(&text, 0xBAu); b_u16(&text, 0x0501u); /* mov dx, 0x0501 (isa-debug-exit) */
    b_u8(&text, 0x30u); b_u8(&text, 0xC0u);    /* xor al, al */
    b_u8(&text, 0xEEu);                        /* out dx, al */
    b_u8(&text, 0xFAu);                        /* cli */
    b_u8(&text, 0xF4u);                        /* hlt */
    b_u8(&text, 0xEBu); b_u8(&text, 0xFCu);    /* jmp $-2 */

    /* __pir_mcu16_putc(char c in AL) */
    uint32_t off_putc = (uint32_t)text.len;
    b_u8(&text, 0xE6u); b_u8(&text, 0xE9u);    /* out 0xE9, al (isa-debugcon stdout) */
    b_u8(&text, 0xC3u);                        /* ret */

    /* __pir_setjmp(void *jb in AX) -> i32 0 in AX:DX
     * Saves callee-saved {BX, BP, SI, DI}, caller SP, and return IP (12 bytes <= 24B). */
    uint32_t off_setjmp = (uint32_t)text.len;
    b_u8(&text, 0x93u);                                           /* xchg bx, ax (bx=jb, ax=orig_bx) */
    b_u8(&text, 0x89u); b_u8(&text, 0x07u);                       /* mov [bx], ax (orig_bx) */
    b_u8(&text, 0x89u); b_u8(&text, 0x6Fu); b_u8(&text, 2u);      /* mov [bx+2], bp */
    b_u8(&text, 0x89u); b_u8(&text, 0x77u); b_u8(&text, 4u);      /* mov [bx+4], si */
    b_u8(&text, 0x89u); b_u8(&text, 0x7Fu); b_u8(&text, 6u);      /* mov [bx+6], di */
    b_u8(&text, 0x89u); b_u8(&text, 0x67u); b_u8(&text, 8u);      /* mov [bx+8], sp */
    b_u8(&text, 0x59u);                                           /* pop cx (return IP) */
    b_u8(&text, 0x51u);                                           /* push cx (keep stack intact) */
    b_u8(&text, 0x89u); b_u8(&text, 0x4Fu); b_u8(&text, 10u);     /* mov [bx+10], cx */
    b_u8(&text, 0x8Bu); b_u8(&text, 0x1Fu);                       /* mov bx, [bx] (restore BX) */
    b_u8(&text, 0x31u); b_u8(&text, 0xC0u);                       /* xor ax, ax */
    b_u8(&text, 0x31u); b_u8(&text, 0xD2u);                       /* xor dx, dx */
    b_u8(&text, 0xC3u);                                           /* ret */

    /* __pir_longjmp(void *jb in AX, int32_t val in DX:CX) -> returns val?val:1 in AX:DX */
    uint32_t off_longjmp = (uint32_t)text.len;
    b_u8(&text, 0x89u); b_u8(&text, 0xC6u);                       /* mov si, ax (si = jb) */
    b_u8(&text, 0x89u); b_u8(&text, 0xD0u);                       /* mov ax, dx (val_lo) */
    b_u8(&text, 0x89u); b_u8(&text, 0xCAu);                       /* mov dx, cx (val_hi) */
    b_u8(&text, 0x89u); b_u8(&text, 0xC1u);                       /* mov cx, ax */
    b_u8(&text, 0x09u); b_u8(&text, 0xD1u);                       /* or  cx, dx */
    b_u8(&text, 0x75u); b_u8(&text, 0x01u);                       /* jnz +1 (skip inc ax) */
    b_u8(&text, 0x40u);                                           /* inc ax */
    b_u8(&text, 0x8Bu); b_u8(&text, 0x1Cu);                       /* mov bx, [si] */
    b_u8(&text, 0x8Bu); b_u8(&text, 0x6Cu); b_u8(&text, 2u);      /* mov bp, [si+2] */
    b_u8(&text, 0x8Bu); b_u8(&text, 0x7Cu); b_u8(&text, 6u);      /* mov di, [si+6] */
    b_u8(&text, 0x8Bu); b_u8(&text, 0x64u); b_u8(&text, 8u);      /* mov sp, [si+8] */
    b_u8(&text, 0x8Bu); b_u8(&text, 0x4Cu); b_u8(&text, 10u);     /* mov cx, [si+10] (ret IP) */
    b_u8(&text, 0x8Bu); b_u8(&text, 0x74u); b_u8(&text, 4u);      /* mov si, [si+4] (restore SI) */
    b_u8(&text, 0x83u); b_u8(&text, 0xC4u); b_u8(&text, 2u);      /* add sp, 2 (pop setjmp ret IP) */
    b_u8(&text, 0xFFu); b_u8(&text, 0xE1u);                       /* jmp cx */
    if ((text.len & 1u) != 0u) b_u8(&text, 0x90u);                /* NOP pad to 2-byte align */

    /* Relocation for call main (sym 7): R_386_PC16, addend = -2 */
    b_u32(&rela, call_main_off);
    b_u32(&rela, (7u << 8u) | R_386_PC16);
    b_u32(&rela, (uint32_t)(int32_t)(-2));

    uint32_t s_start   = b_str(&strtab, "_start");
    uint32_t s_putc    = b_str(&strtab, "__pir_mcu16_putc");
    uint32_t s_exit    = b_str(&strtab, "__pir_mcu16_exit");
    uint32_t s_setjmp  = b_str(&strtab, "__pir_setjmp");
    uint32_t s_longjmp = b_str(&strtab, "__pir_longjmp");
    uint32_t s_main    = b_str(&strtab, "main");

    struct { uint32_t nm, val, sz; uint8_t info; uint16_t shndx; } syms[8] = {
        { 0u,        0u,          0u, 0x00u, 0u },
        { 0u,        0u,          0u, 0x03u, 1u },
        { s_start,   off_start,   off_exit - off_start,             0x12u, 1u },
        { s_putc,    off_putc,    off_setjmp - off_putc,            0x12u, 1u },
        { s_exit,    off_exit,    off_putc - off_exit,              0x12u, 1u },
        { s_setjmp,  off_setjmp,  off_longjmp - off_setjmp,         0x12u, 1u },
        { s_longjmp, off_longjmp, (uint32_t)text.len - off_longjmp, 0x12u, 1u },
        { s_main,    0u,          0u, 0x10u, 0u }
    };
    for (int i = 0; i < 8; ++i) {
        b_u32(&symtab, syms[i].nm);
        b_u32(&symtab, syms[i].val);
        b_u32(&symtab, syms[i].sz);
        b_u8(&symtab, syms[i].info);
        b_u8(&symtab, 0u);
        b_u16(&symtab, syms[i].shndx);
    }

    uint32_t sh_text  = b_str(&shstr, ".text.startup");
    uint32_t sh_rela  = b_str(&shstr, ".rela.text.startup");
    uint32_t sh_sym   = b_str(&shstr, ".symtab");
    uint32_t sh_str   = b_str(&shstr, ".strtab");
    uint32_t sh_shstr = b_str(&shstr, ".shstrtab");

    uint32_t o_text  = 52u;
    uint32_t o_rela  = (o_text + (uint32_t)text.len + 3u) & ~3u;
    uint32_t o_sym   = o_rela + (uint32_t)rela.len;
    uint32_t o_str   = o_sym  + (uint32_t)symtab.len;
    uint32_t o_shstr = o_str  + (uint32_t)strtab.len;
    uint32_t o_shdr  = (o_shstr + (uint32_t)shstr.len + 3u) & ~3u;

    Buf elf = {0};
    uint8_t ident[16] = { 0x7Fu, 'E', 'L', 'F', 1u, 1u, 1u, 0u, 0,0,0,0,0,0,0,0 };
    b_push(&elf, ident, 16u);
    b_u16(&elf, 1u);             /* ET_REL */
    b_u16(&elf, EM_386);         /* e_machine = 3 */
    b_u32(&elf, 1u);             /* EV_CURRENT */
    b_u32(&elf, 0u);             /* e_entry */
    b_u32(&elf, 0u);             /* e_phoff */
    b_u32(&elf, o_shdr);         /* e_shoff */
    b_u32(&elf, EF_I8086_REAL);  /* e_flags = 0x0001 */
    b_u16(&elf, 52u);            /* e_ehsize */
    b_u16(&elf, 0u);             /* e_phentsize */
    b_u16(&elf, 0u);             /* e_phnum */
    b_u16(&elf, 40u);            /* e_shentsize */
    b_u16(&elf, 6u);             /* e_shnum */
    b_u16(&elf, 5u);             /* e_shstrndx */

    b_push(&elf, text.data, text.len);
    while (elf.len < o_rela) b_u8(&elf, 0u);
    b_push(&elf, rela.data, rela.len);
    b_push(&elf, symtab.data, symtab.len);
    b_push(&elf, strtab.data, strtab.len);
    b_push(&elf, shstr.data, shstr.len);
    while (elf.len < o_shdr) b_u8(&elf, 0u);

    struct { uint32_t nm, ty, fl, ad, of, sz, lk, in, al, es; } shs[6] = {
        { 0u,       0u, 0u, 0u, 0u,      0u,                  0u, 0u, 0u, 0u  },
        { sh_text,  1u, 6u, 0u, o_text,  (uint32_t)text.len,  0u, 0u, 2u, 0u  },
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
 * Strict Intel 8086 Instruction-Boundary Opcode Validator
 * ========================================================================= */

static size_t modrm_len16(const uint8_t *code, size_t pos, size_t len) {
    if (pos >= len) return 0u;
    uint8_t m = code[pos];
    uint8_t mod = (uint8_t)(m >> 6u);
    uint8_t rm  = (uint8_t)(m & 7u);
    if (mod == 0u) return (rm == 6u) ? 3u : 1u;
    if (mod == 1u) return 2u;
    if (mod == 2u) return 3u;
    return 1u;
}

static bool validate_strict_8086_text(const uint8_t *code, size_t len, uint32_t base_vaddr) {
    size_t pos = 0u;
    while (pos < len) {
        size_t start = pos;
        /* Skip valid 8086 prefixes (segment overrides, LOCK, REP/REPNE). */
        while (pos < len) {
            uint8_t b = code[pos];
            if (b == 0x26u || b == 0x2Eu || b == 0x36u || b == 0x3Eu ||
                b == 0xF0u || b == 0xF2u || b == 0xF3u) {
                pos++;
            } else {
                break;
            }
        }
        if (pos >= len) break;
        uint8_t op = code[pos++];

        /* Reject any 186/286/386+ opcode! */
        if (op == 0x0Fu || (op >= 0x60u && op <= 0x6Fu) ||
            op == 0xC0u || op == 0xC1u || op == 0xC8u || op == 0xC9u ||
            op == 0xD6u || op == 0xF1u) {
            fprintf(stderr, "i8086_tool: non-8086 opcode 0x%02x at 0x%04x\n",
                    op, (unsigned)(base_vaddr + start));
            return false;
        }

        /* Compute remaining operand bytes for every valid 8086 opcode. */
        size_t extra = 0u;
        if ((op <= 0x3Fu && (op & 7u) <= 3u) ||
            (op >= 0x84u && op <= 0x8Eu) || op == 0x8Fu ||
            op == 0xC4u || op == 0xC5u ||
            (op >= 0xD0u && op <= 0xD3u) ||
            (op >= 0xD8u && op <= 0xDFu) ||
            op == 0xFEu || op == 0xFFu) {
            extra = modrm_len16(code, pos, len);
        } else if (op == 0x80u || op == 0x82u || op == 0x83u || op == 0xC6u) {
            extra = modrm_len16(code, pos, len) + 1u;
        } else if (op == 0x81u || op == 0xC7u) {
            extra = modrm_len16(code, pos, len) + 2u;
        } else if (op == 0xF6u || op == 0xF7u) {
            uint8_t reg = (pos < len) ? (uint8_t)((code[pos] >> 3u) & 7u) : 0u;
            extra = modrm_len16(code, pos, len);
            if (reg == 0u || reg == 1u) extra += (op == 0xF6u) ? 1u : 2u; /* TEST rm, imm */
        } else if ((op <= 0x3Fu && (op & 7u) == 4u) ||
                   (op >= 0x70u && op <= 0x7Fu) ||
                   op == 0xA8u || (op >= 0xB0u && op <= 0xB7u) ||
                   op == 0xCDu || op == 0xD4u || op == 0xD5u ||
                   (op >= 0xE0u && op <= 0xE7u) || op == 0xEBu) {
            extra = 1u;
        } else if ((op <= 0x3Fu && (op & 7u) == 5u) ||
                   (op >= 0xA0u && op <= 0xA3u) || op == 0xA9u ||
                   (op >= 0xB8u && op <= 0xBFu) ||
                   op == 0xC2u || op == 0xCAu ||
                   op == 0xE8u || op == 0xE9u) {
            extra = 2u;
        } else if (op == 0x9Au || op == 0xEAu) {
            extra = 4u;
        }
        if (pos + extra > len) {
            fprintf(stderr, "i8086_tool: truncated 8086 instruction 0x%02x at 0x%04x\n",
                    op, (unsigned)(base_vaddr + start));
            return false;
        }
        pos += extra;
    }
    return true;
}

/* =========================================================================
 * ELF32 -> Bootable 1.44 MB Intel 8086 Real Mode Floppy Builder
 * ========================================================================= */

static int elf_to_floppy(const char *elf_path, const char *img_path) {
    FILE *fp = fopen(elf_path, "rb");
    if (!fp) { perror("fopen"); return 1; }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1u, (size_t)fsz, fp) != (size_t)fsz) {
        fclose(fp); free(raw); return 1;
    }
    fclose(fp);

    if (fsz < 52 || memcmp(raw, "\x7f" "ELF", 4) != 0 || rd16(raw + 18u) != EM_386) {
        fprintf(stderr, "i8086_tool: not an EM_386 ELF32 file: %s\n", elf_path);
        free(raw);
        return 1;
    }

    uint32_t e_entry = rd32(raw + 24u);
    uint32_t e_phoff = rd32(raw + 28u);
    uint32_t e_shoff = rd32(raw + 32u);
    uint16_t e_phent = rd16(raw + 42u);
    uint16_t e_phnum = rd16(raw + 44u);
    uint16_t e_shent = rd16(raw + 46u);
    uint16_t e_shnum = rd16(raw + 48u);

    /* Validate strictly authentic Intel 8086 opcodes in every executable section! */
    for (uint16_t i = 0u; i < e_shnum; ++i) {
        const uint8_t *sh = raw + e_shoff + (uint32_t)i * e_shent;
        uint32_t sh_type  = rd32(sh + 4u);
        uint32_t sh_flags = rd32(sh + 8u);
        uint32_t sh_addr  = rd32(sh + 12u);
        uint32_t sh_off   = rd32(sh + 16u);
        uint32_t sh_size  = rd32(sh + 20u);
        if (sh_type == 1u && (sh_flags & 4u) != 0u && sh_size > 0u) {
            if ((uint64_t)sh_off + sh_size > (uint64_t)fsz) {
                fprintf(stderr, "i8086_tool: section out of bounds\n");
                free(raw);
                return 1;
            }
            if (!validate_strict_8086_text(raw + sh_off, sh_size, sh_addr)) {
                free(raw);
                return 1;
            }
        }
    }

    /* Pack flat 64 KiB segment image (0x0000..0xFFFF). */
    uint8_t *seg = (uint8_t *)calloc(65536u, 1u);
    if (!seg) abort();
    uint32_t img_end = 0u;
    uint32_t mem_end = 0u;

    for (uint16_t i = 0u; i < e_phnum; ++i) {
        const uint8_t *ph = raw + e_phoff + (uint32_t)i * e_phent;
        if (rd32(ph) != 1u) continue; /* PT_LOAD */
        uint32_t p_off    = rd32(ph + 4u);
        uint32_t p_vaddr  = rd32(ph + 8u);
        uint32_t p_filesz = rd32(ph + 16u);
        uint32_t p_memsz  = rd32(ph + 20u);
        if (p_vaddr + p_memsz > 0xFA00u) {
            fprintf(stderr, "i8086_tool: 64 KiB segment overflow (vaddr=0x%x memsz=0x%x)\n",
                    p_vaddr, p_memsz);
            free(seg); free(raw);
            return 2; /* Dedicated exit code 2: program exceeded 64 KiB Real Mode segment */
        }
        if (p_filesz > 0u) {
            memcpy(seg + p_vaddr, raw + p_off, p_filesz);
            if (p_vaddr + p_filesz > img_end) img_end = p_vaddr + p_filesz;
        }
        if (p_vaddr + p_memsz > mem_end) mem_end = p_vaddr + p_memsz;
    }
    free(raw);

    if (e_entry >= 0xFFFEu) {
        fprintf(stderr, "i8086_tool: entry 0x%x out of 16-bit segment\n", e_entry);
        free(seg);
        return 1;
    }

    uint32_t n_sectors = (img_end + 511u) / 512u;
    if (n_sectors == 0u) n_sectors = 1u;
    uint32_t loaded_end = n_sectors * 512u;
    if (loaded_end > 65536u) loaded_end = 65536u;

    /* Build 1.44 MB bootable floppy image */
    uint8_t *floppy = (uint8_t *)calloc(FLOPPY_SIZE, 1u);
    if (!floppy) abort();

    /* Assemble 512-byte Real Mode BIOS INT 13h boot sector at 0x0000:0x7C00 */
    Buf boot = {0};
    b_u8(&boot, 0xFAu);                                        /* cli */
    b_u8(&boot, 0x31u); b_u8(&boot, 0xC0u);                    /* xor ax, ax */
    b_u8(&boot, 0x8Eu); b_u8(&boot, 0xD8u);                    /* mov ds, ax */
    b_u8(&boot, 0x8Eu); b_u8(&boot, 0xD0u);                    /* mov ss, ax */
    b_u8(&boot, 0xBCu); b_u16(&boot, 0x7C00u);                 /* mov sp, 0x7C00 */
    b_u8(&boot, 0xFBu);                                        /* sti */
    b_u8(&boot, 0xFCu);                                        /* cld */
    b_u8(&boot, 0x89u); b_u8(&boot, 0xD5u);                    /* mov bp, dx (save boot drive in BP) */
    b_u8(&boot, 0xB8u); b_u16(&boot, 0x1000u);                 /* mov ax, 0x1000 */
    b_u8(&boot, 0x8Eu); b_u8(&boot, 0xC0u);                    /* mov es, ax */
    b_u8(&boot, 0xBEu); b_u16(&boot, 1u);                      /* mov si, 1 (LBA 1 = sector 2) */
    b_u8(&boot, 0xBFu); b_u16(&boot, (uint16_t)n_sectors);     /* mov di, n_sectors */

    /* Sector load loop (1.44MB floppy: 18 spt, 2 heads) */
    size_t loop_off = boot.len;
    b_u8(&boot, 0x89u); b_u8(&boot, 0xF0u);                    /* mov ax, si */
    b_u8(&boot, 0x31u); b_u8(&boot, 0xD2u);                    /* xor dx, dx */
    b_u8(&boot, 0xB9u); b_u16(&boot, 18u);                     /* mov cx, 18 */
    b_u8(&boot, 0xF7u); b_u8(&boot, 0xF1u);                    /* div cx -> ax=track, dx=s-1 */
    b_u8(&boot, 0x42u);                                        /* inc dx -> dl=sector (1..18) */
    b_u8(&boot, 0x88u); b_u8(&boot, 0xD1u);                    /* mov cl, dl */
    b_u8(&boot, 0x31u); b_u8(&boot, 0xD2u);                    /* xor dx, dx */
    b_u8(&boot, 0xBBu); b_u16(&boot, 2u);                      /* mov bx, 2 */
    b_u8(&boot, 0xF7u); b_u8(&boot, 0xF3u);                    /* div bx -> ax=cyl, dx=head */
    b_u8(&boot, 0x88u); b_u8(&boot, 0xC5u);                    /* mov ch, al */
    b_u8(&boot, 0x88u); b_u8(&boot, 0xD6u);                    /* mov dh, dl */
    b_u8(&boot, 0x89u); b_u8(&boot, 0xE8u);                    /* mov ax, bp */
    b_u8(&boot, 0x88u); b_u8(&boot, 0xC2u);                    /* mov dl, al (boot drive) */
    b_u8(&boot, 0x31u); b_u8(&boot, 0xDBu);                    /* xor bx, bx (ES:0000) */
    b_u8(&boot, 0xB8u); b_u16(&boot, 0x0201u);                 /* mov ax, 0x0201 (read 1 sector) */
    b_u8(&boot, 0xCDu); b_u8(&boot, 0x13u);                    /* int 0x13 */
    b_u8(&boot, 0x8Cu); b_u8(&boot, 0xC0u);                    /* mov ax, es */
    b_u8(&boot, 0x05u); b_u16(&boot, 0x0020u);                 /* add ax, 0x0020 (+512 bytes) */
    b_u8(&boot, 0x8Eu); b_u8(&boot, 0xC0u);                    /* mov es, ax */
    b_u8(&boot, 0x46u);                                        /* inc si */
    b_u8(&boot, 0x4Fu);                                        /* dec di */
    int8_t rel_loop = (int8_t)((int32_t)loop_off - (int32_t)(boot.len + 2u));
    b_u8(&boot, 0x75u); b_u8(&boot, (uint8_t)rel_loop);        /* jnz loop */

    /* Switch to program segment 0x1000, zero .bss [loaded_end..0xFFFE), and far jump to _start */
    b_u8(&boot, 0xFAu);                                        /* cli */
    b_u8(&boot, 0xB8u); b_u16(&boot, 0x1000u);                 /* mov ax, 0x1000 */
    b_u8(&boot, 0x8Eu); b_u8(&boot, 0xD8u);                    /* mov ds, ax */
    b_u8(&boot, 0x8Eu); b_u8(&boot, 0xC0u);                    /* mov es, ax */
    b_u8(&boot, 0x8Eu); b_u8(&boot, 0xD0u);                    /* mov ss, ax */
    b_u8(&boot, 0xBCu); b_u16(&boot, 0xFFFEu);                 /* mov sp, 0xFFFE */
    b_u8(&boot, 0xFCu);                                        /* cld */
    if (loaded_end < 0xFFFEu) {
        uint16_t zcnt = (uint16_t)(0xFFFEu - loaded_end);
        b_u8(&boot, 0xBFu); b_u16(&boot, (uint16_t)loaded_end);/* mov di, loaded_end */
        b_u8(&boot, 0xB9u); b_u16(&boot, zcnt);                /* mov cx, zcnt */
        b_u8(&boot, 0x30u); b_u8(&boot, 0xC0u);                /* xor al, al */
        b_u8(&boot, 0xF3u); b_u8(&boot, 0xAAu);                /* rep stosb */
    }
    b_u8(&boot, 0x31u); b_u8(&boot, 0xEDu);                    /* xor bp, bp */
    b_u8(&boot, 0xEAu);                                        /* jmp far 0x1000:e_entry */
    b_u16(&boot, (uint16_t)e_entry);
    b_u16(&boot, 0x1000u);

    if (boot.len > 510u) {
        fprintf(stderr, "i8086_tool: boot sector overflow (%zu bytes)\n", boot.len);
        free(boot.data); free(seg); free(floppy);
        return 1;
    }
    memcpy(floppy, boot.data, boot.len);
    floppy[510] = 0x55u;
    floppy[511] = 0xAAu;
    memcpy(floppy + 512u, seg, loaded_end);

    FILE *out = fopen(img_path, "wb");
    if (!out) { perror("fopen"); free(boot.data); free(seg); free(floppy); return 1; }
    fwrite(floppy, 1u, FLOPPY_SIZE, out);
    fclose(out);
    free(boot.data); free(seg); free(floppy);
    return 0;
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
        if (!out) {
            fprintf(stderr, "usage: i8086_tool --emit-crt [--i16|--i32|--sret] <out.o>\n");
            return 2;
        }
        return emit_crt_obj(out, mode);
    }
    if (argc == 4 && strcmp(argv[1], "--elf2floppy") == 0) {
        return elf_to_floppy(argv[2], argv[3]);
    }
    fprintf(stderr, "usage: i8086_tool --emit-crt [--i16|--i32|--sret] <out.o>\n"
                    "       i8086_tool --elf2floppy <prog.elf> <out.img>\n");
    return 2;
}
