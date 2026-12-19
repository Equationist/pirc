/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Exact C99 AVR (ATmega1280) ELF32 Cycle-Accurate CPU Simulator
 * (Atmel AVR Instruction Set Manual DS40002198A, 16-bit word PC / 128 KiB Flash).
 *   - 128 KiB Flash (64K x 16-bit words), 8 KiB SRAM (0x0200..0x21FF)
 *   - Unified data space: 0x0000..0x001F (r0..r31), 0x0020..0x01FF (I/O), 0x0200..0x21FF (SRAM)
 *   - MMIO 0x00C6 (UDR0 write): stdout putchar
 *   - MMIO 0x00CE (UDR1 write): halt with exit(val & 0xFF)
 *   - Exact cycle timings per instruction + peak stack tracking
 *
 * Usage:
 *   avr_cycle_sim [--cycles] [--max-steps N] <binary.elf>
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AVR_FLASH_BYTES (128u * 1024u)
#define AVR_DATA_BYTES  (64u * 1024u)
#define AVR_DEFAULT_MAX_STEPS UINT64_C(200000000)

/* SREG bits */
#define SREG_C 0x01u
#define SREG_Z 0x02u
#define SREG_N 0x04u
#define SREG_V 0x08u
#define SREG_S 0x10u
#define SREG_H 0x20u
#define SREG_T 0x40u
#define SREG_I 0x80u

/* I/O port offsets (data addr = 0x20 + port) */
#define IO_RAMPZ 0x3Bu
#define IO_SPL   0x3Du
#define IO_SPH   0x3Eu
#define IO_SREG  0x3Fu

typedef struct {
    uint8_t  flash[AVR_FLASH_BYTES];
    uint8_t  data[AVR_DATA_BYTES]; /* [0..31]=r0..r31, [0x20..0x1FF]=IO, [0x200..0x21FF]=SRAM */
    uint32_t pc;                   /* Word PC (0..65535) */
    uint64_t cycles;
    uint64_t insns;
    uint16_t sp_init;
    uint16_t sp_min;
    bool     sp_valid;
    bool     halted;
    int      exit_code;
} AvrState;

static inline uint8_t sreg_get(const AvrState *s) { return s->data[0x20u + IO_SREG]; }
static inline void sreg_set(AvrState *s, uint8_t v) { s->data[0x20u + IO_SREG] = v; }

static inline uint16_t sp_get(const AvrState *s) {
    return (uint16_t)((uint16_t)s->data[0x20u + IO_SPL] |
                      ((uint16_t)s->data[0x20u + IO_SPH] << 8u));
}

static inline void sp_set(AvrState *s, uint16_t v) {
    s->data[0x20u + IO_SPL] = (uint8_t)(v & 0xFFu);
    s->data[0x20u + IO_SPH] = (uint8_t)((v >> 8u) & 0xFFu);
    if (v >= 0x0200u && v <= 0x21FFu) {
        if (!s->sp_valid || v > s->sp_init) {
            s->sp_valid = true;
            s->sp_init  = v;
            s->sp_min   = v;
        } else if (v < s->sp_min) {
            s->sp_min = v;
        }
    }
}

static inline uint16_t reg16_get(const AvrState *s, uint32_t lo) {
    return (uint16_t)((uint16_t)s->data[lo] | ((uint16_t)s->data[lo + 1u] << 8u));
}

static inline void reg16_set(AvrState *s, uint32_t lo, uint16_t v) {
    s->data[lo]      = (uint8_t)(v & 0xFFu);
    s->data[lo + 1u] = (uint8_t)((v >> 8u) & 0xFFu);
}

static inline uint16_t flash_word(const AvrState *s, uint32_t word_addr) {
    uint32_t ba = (word_addr & 0xFFFFu) * 2u;
    return (uint16_t)((uint16_t)s->flash[ba] | ((uint16_t)s->flash[ba + 1u] << 8u));
}

static inline bool is_two_word_insn(uint16_t op) {
    /* LDS (1001 000d dddd 0000), STS (1001 001d dddd 0000),
     * JMP (1001 010k kkkk 110k), CALL (1001 010k kkkk 111k) */
    if ((op & 0xFE0Fu) == 0x9000u) return true;
    if ((op & 0xFE0Fu) == 0x9200u) return true;
    if ((op & 0xFE0Cu) == 0x940Cu) return true;
    return false;
}

static uint8_t data_read(const AvrState *s, uint16_t addr) {
    return s->data[addr];
}

static void data_write(AvrState *s, uint16_t addr, uint8_t val) {
    if (addr == 0x00C6u) { /* UDR0: stdout */
        fputc((int)val, stdout);
        return;
    }
    if (addr == 0x00CEu) { /* UDR1: exit code */
        s->halted = true;
        s->exit_code = (int)val;
        return;
    }
    s->data[addr] = val;
    if (addr == (0x20u + IO_SPL) || addr == (0x20u + IO_SPH)) {
        uint16_t sp = sp_get(s);
        if (sp >= 0x0200u && sp <= 0x21FFu) {
            if (!s->sp_valid || sp > s->sp_init) {
                s->sp_valid = true;
                s->sp_init  = sp;
                s->sp_min   = sp;
            } else if (sp < s->sp_min) {
                s->sp_min = sp;
            }
        }
    }
}

static void stack_push8(AvrState *s, uint8_t v) {
    uint16_t sp = sp_get(s);
    data_write(s, sp, v);
    sp_set(s, (uint16_t)(sp - 1u));
}

static uint8_t stack_pop8(AvrState *s) {
    uint16_t sp = (uint16_t)(sp_get(s) + 1u);
    sp_set(s, sp);
    return data_read(s, sp);
}

static void push_pc(AvrState *s, uint32_t ret_pc) {
    /* ATmega1280 (128 KiB Flash, 16-bit word PC): push low byte then high byte */
    stack_push8(s, (uint8_t)(ret_pc & 0xFFu));
    stack_push8(s, (uint8_t)((ret_pc >> 8u) & 0xFFu));
}

static uint32_t pop_pc(AvrState *s) {
    uint8_t hi = stack_pop8(s);
    uint8_t lo = stack_pop8(s);
    return ((uint32_t)hi << 8u) | (uint32_t)lo;
}

static void update_s_flag(AvrState *s) {
    uint8_t sr = sreg_get(s);
    uint8_t nv = ((sr & SREG_N) ? 1u : 0u) ^ ((sr & SREG_V) ? 1u : 0u);
    if (nv) sr |= SREG_S; else sr &= (uint8_t)~SREG_S;
    sreg_set(s, sr);
}

static void set_logic_flags(AvrState *s, uint8_t r) {
    uint8_t sr = sreg_get(s) & (uint8_t)~(SREG_V | SREG_N | SREG_Z | SREG_S);
    if (r == 0u) sr |= SREG_Z;
    if (r & 0x80u) sr |= SREG_N | SREG_S;
    sreg_set(s, sr);
}

static uint8_t do_add8(AvrState *s, uint8_t rd, uint8_t rr, uint8_t cin) {
    uint16_t res16 = (uint16_t)rd + (uint16_t)rr + (uint16_t)cin;
    uint8_t r = (uint8_t)res16;
    uint8_t sr = sreg_get(s) & (uint8_t)~(SREG_H | SREG_S | SREG_V | SREG_N | SREG_Z | SREG_C);
    if (res16 > 0xFFu) sr |= SREG_C;
    if (r == 0u) sr |= SREG_Z;
    if (r & 0x80u) sr |= SREG_N;
    if (((rd & rr & ~r) | (~rd & ~rr & r)) & 0x80u) sr |= SREG_V;
    if (((rd & rr) | (rr & ~r) | (~r & rd)) & 0x08u) sr |= SREG_H;
    sreg_set(s, sr);
    update_s_flag(s);
    return r;
}

static uint8_t do_sub8(AvrState *s, uint8_t rd, uint8_t rr, uint8_t cin, bool keep_z) {
    uint16_t res16 = (uint16_t)rd - (uint16_t)rr - (uint16_t)cin;
    uint8_t r = (uint8_t)res16;
    uint8_t old_z = sreg_get(s) & SREG_Z;
    uint8_t sr = sreg_get(s) & (uint8_t)~(SREG_H | SREG_S | SREG_V | SREG_N | SREG_Z | SREG_C);
    if (res16 > 0xFFu) sr |= SREG_C;
    if (keep_z) {
        if (r == 0u && old_z) sr |= SREG_Z;
    } else {
        if (r == 0u) sr |= SREG_Z;
    }
    if (r & 0x80u) sr |= SREG_N;
    if (((rd & ~rr & ~r) | (~rd & rr & r)) & 0x80u) sr |= SREG_V;
    if (((~rd & rr) | (rr & r) | (r & ~rd)) & 0x08u) sr |= SREG_H;
    sreg_set(s, sr);
    update_s_flag(s);
    return r;
}

static void do_skip_if(AvrState *s, bool cond) {
    if (!cond) {
        s->cycles += 1u;
        return;
    }
    uint16_t next_op = flash_word(s, s->pc);
    if (is_two_word_insn(next_op)) {
        s->pc = (s->pc + 2u) & 0xFFFFu;
        s->cycles += 3u;
    } else {
        s->pc = (s->pc + 1u) & 0xFFFFu;
        s->cycles += 2u;
    }
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static bool load_elf(AvrState *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "avr_cycle_sim: cannot open %s\n", path); return false; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 52) { fclose(f); fprintf(stderr, "avr_cycle_sim: ELF too small\n"); return false; }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1u, (size_t)fsz, f) != (size_t)fsz) {
        free(buf); fclose(f); fprintf(stderr, "avr_cycle_sim: read error\n"); return false;
    }
    fclose(f);

    if (buf[0] != 0x7F || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        free(buf); fprintf(stderr, "avr_cycle_sim: not an ELF file\n"); return false;
    }
    uint32_t e_entry = rd_le32(buf + 24);
    uint32_t e_phoff = rd_le32(buf + 28);
    uint16_t e_phentsize = rd_le16(buf + 42);
    uint16_t e_phnum = rd_le16(buf + 44);

    memset(s->flash, 0xFF, sizeof(s->flash));
    memset(s->data, 0, sizeof(s->data));

    for (uint16_t i = 0u; i < e_phnum; ++i) {
        uint32_t off = e_phoff + (uint32_t)i * (uint32_t)e_phentsize;
        uint32_t p_type   = rd_le32(buf + off + 0);
        uint32_t p_offset = rd_le32(buf + off + 4);
        uint32_t p_vaddr  = rd_le32(buf + off + 8);
        uint32_t p_paddr  = rd_le32(buf + off + 12);
        uint32_t p_filesz = rd_le32(buf + off + 16);
        if (p_type != 1u || p_filesz == 0u) continue;
        /* Load Flash LMA segments (p_paddr < 0x800000); skip SRAM-only BSS */
        uint32_t lma = (p_paddr < 0x800000u) ? p_paddr : p_vaddr;
        if (lma >= 0x800000u) continue;
        if (lma + p_filesz > AVR_FLASH_BYTES || p_offset + p_filesz > (uint32_t)fsz) {
            free(buf);
            fprintf(stderr, "avr_cycle_sim: flash segment out of range (0x%x+0x%x)\n", lma, p_filesz);
            return false;
        }
        memcpy(s->flash + lma, buf + p_offset, p_filesz);
    }
    free(buf);
    s->pc = (e_entry >> 1u) & 0xFFFFu;
    return true;
}

static void avr_step(AvrState *s) {
    uint16_t op = flash_word(s, s->pc);
    s->pc = (s->pc + 1u) & 0xFFFFu;
    s->insns++;

    uint32_t d5 = (op >> 4u) & 0x1Fu;
    uint32_t r5 = (op & 0x0Fu) | (((op >> 9u) & 1u) << 4u);
    uint32_t d4 = 16u + ((op >> 4u) & 0x0Fu);
    uint8_t  k8 = (uint8_t)((op & 0x0Fu) | (((op >> 8u) & 0x0Fu) << 4u));

    switch (op >> 12u) {
        case 0x0u: {
            if (op == 0x0000u) { s->cycles += 1u; return; } /* NOP */
            if ((op & 0xFF00u) == 0x0100u) { /* MOVW Rd+1:Rd, Rr+1:Rr */
                uint32_t dd = ((op >> 4u) & 0x0Fu) * 2u;
                uint32_t rr = (op & 0x0Fu) * 2u;
                s->data[dd]      = s->data[rr];
                s->data[dd + 1u] = s->data[rr + 1u];
                s->cycles += 1u;
                return;
            }
            if ((op & 0xFF00u) == 0x0200u) { /* MULS Rd, Rr (r16..r31) */
                int8_t a = (int8_t)s->data[16u + ((op >> 4u) & 0x0Fu)];
                int8_t b = (int8_t)s->data[16u + (op & 0x0Fu)];
                uint16_t prod = (uint16_t)((int16_t)a * (int16_t)b);
                reg16_set(s, 0u, prod);
                uint8_t sr = sreg_get(s) & (uint8_t)~(SREG_C | SREG_Z);
                if (prod & 0x8000u) sr |= SREG_C;
                if (prod == 0u) sr |= SREG_Z;
                sreg_set(s, sr);
                s->cycles += 2u;
                return;
            }
            if ((op & 0xFF00u) == 0x0300u) { /* MULSU / FMUL / FMULS / FMULSU */
                uint32_t dd = 16u + ((op >> 4u) & 7u);
                uint32_t rr = 16u + (op & 7u);
                uint32_t sub = ((op >> 6u) & 2u) | ((op >> 3u) & 1u);
                uint16_t prod = 0u;
                uint8_t carry = 0u;
                if (sub == 0u) { /* MULSU */
                    int16_t p = (int16_t)(int8_t)s->data[dd] * (int16_t)(uint8_t)s->data[rr];
                    prod = (uint16_t)p;
                    carry = (prod & 0x8000u) ? 1u : 0u;
                } else if (sub == 1u) { /* FMUL */
                    uint16_t p = (uint16_t)((uint16_t)s->data[dd] * (uint16_t)s->data[rr]);
                    carry = (p & 0x8000u) ? 1u : 0u;
                    prod = (uint16_t)(p << 1u);
                } else if (sub == 2u) { /* FMULS */
                    int16_t p = (int16_t)((int16_t)(int8_t)s->data[dd] * (int16_t)(int8_t)s->data[rr]);
                    carry = (((uint16_t)p) & 0x8000u) ? 1u : 0u;
                    prod = (uint16_t)(((uint16_t)p) << 1u);
                } else { /* FMULSU */
                    int16_t p = (int16_t)((int16_t)(int8_t)s->data[dd] * (int16_t)(uint8_t)s->data[rr]);
                    carry = (((uint16_t)p) & 0x8000u) ? 1u : 0u;
                    prod = (uint16_t)(((uint16_t)p) << 1u);
                }
                reg16_set(s, 0u, prod);
                uint8_t sr = sreg_get(s) & (uint8_t)~(SREG_C | SREG_Z);
                if (carry) sr |= SREG_C;
                if (prod == 0u) sr |= SREG_Z;
                sreg_set(s, sr);
                s->cycles += 2u;
                return;
            }
            uint32_t sub = (op >> 10u) & 3u;
            if (sub == 1u) { /* CPC */
                (void)do_sub8(s, s->data[d5], s->data[r5], (sreg_get(s) & SREG_C) ? 1u : 0u, true);
            } else if (sub == 2u) { /* SBC */
                s->data[d5] = do_sub8(s, s->data[d5], s->data[r5], (sreg_get(s) & SREG_C) ? 1u : 0u, true);
            } else { /* ADD */
                s->data[d5] = do_add8(s, s->data[d5], s->data[r5], 0u);
            }
            s->cycles += 1u;
            return;
        }

        case 0x1u: {
            uint32_t sub = (op >> 10u) & 3u;
            if (sub == 0u) { /* CPSE */
                do_skip_if(s, s->data[d5] == s->data[r5]);
                return;
            } else if (sub == 1u) { /* CP */
                (void)do_sub8(s, s->data[d5], s->data[r5], 0u, false);
            } else if (sub == 2u) { /* SUB */
                s->data[d5] = do_sub8(s, s->data[d5], s->data[r5], 0u, false);
            } else { /* ADC */
                s->data[d5] = do_add8(s, s->data[d5], s->data[r5], (sreg_get(s) & SREG_C) ? 1u : 0u);
            }
            s->cycles += 1u;
            return;
        }

        case 0x2u: {
            uint32_t sub = (op >> 10u) & 3u;
            uint8_t r = 0u;
            if (sub == 0u)      { r = (uint8_t)(s->data[d5] & s->data[r5]); set_logic_flags(s, r); s->data[d5] = r; }
            else if (sub == 1u) { r = (uint8_t)(s->data[d5] ^ s->data[r5]); set_logic_flags(s, r); s->data[d5] = r; }
            else if (sub == 2u) { r = (uint8_t)(s->data[d5] | s->data[r5]); set_logic_flags(s, r); s->data[d5] = r; }
            else                { s->data[d5] = s->data[r5]; } /* MOV */
            s->cycles += 1u;
            return;
        }

        case 0x3u: (void)do_sub8(s, s->data[d4], k8, 0u, false); s->cycles += 1u; return; /* CPI */
        case 0x4u: s->data[d4] = do_sub8(s, s->data[d4], k8, (sreg_get(s) & SREG_C) ? 1u : 0u, true); s->cycles += 1u; return; /* SBCI */
        case 0x5u: s->data[d4] = do_sub8(s, s->data[d4], k8, 0u, false); s->cycles += 1u; return; /* SUBI */
        case 0x6u: s->data[d4] = (uint8_t)(s->data[d4] | k8); set_logic_flags(s, s->data[d4]); s->cycles += 1u; return; /* ORI */
        case 0x7u: s->data[d4] = (uint8_t)(s->data[d4] & k8); set_logic_flags(s, s->data[d4]); s->cycles += 1u; return; /* ANDI */

        case 0x8u:
        case 0xAu: { /* LDD / STD with Y (r28:29) or Z (r30:31) + 6-bit disp q */
            uint16_t q = (uint16_t)((op & 7u) | (((op >> 10u) & 3u) << 3u) | (((op >> 13u) & 1u) << 5u));
            uint32_t ptr_reg = (op & 0x0008u) ? 28u : 30u;
            uint16_t ea = (uint16_t)(reg16_get(s, ptr_reg) + q);
            if (op & 0x0200u) data_write(s, ea, s->data[d5]);
            else              s->data[d5] = data_read(s, ea);
            s->cycles += 2u;
            return;
        }

        case 0x9u: {
            uint32_t sub4 = (op >> 8u) & 0x0Fu;
            if (sub4 <= 3u) { /* LD/ST/LDS/STS/LPM/ELPM/PUSH/POP/XCH/etc. */
                bool is_st = ((op & 0x0200u) != 0u);
                uint32_t mode = op & 0x0Fu;
                if (!is_st && mode == 0u) { /* LDS Rd, k16 */
                    uint16_t addr = flash_word(s, s->pc);
                    s->pc = (s->pc + 1u) & 0xFFFFu;
                    s->data[d5] = data_read(s, addr);
                    s->cycles += 2u;
                    return;
                }
                if (is_st && mode == 0u) { /* STS k16, Rr */
                    uint16_t addr = flash_word(s, s->pc);
                    s->pc = (s->pc + 1u) & 0xFFFFu;
                    data_write(s, addr, s->data[d5]);
                    s->cycles += 2u;
                    return;
                }
                if (!is_st && (mode == 1u || mode == 2u)) { /* LD Z+ / -Z */
                    uint16_t z = reg16_get(s, 30u);
                    if (mode == 2u) { z = (uint16_t)(z - 1u); reg16_set(s, 30u, z); }
                    s->data[d5] = data_read(s, z);
                    if (mode == 1u) reg16_set(s, 30u, (uint16_t)(z + 1u));
                    s->cycles += 2u;
                    return;
                }
                if (is_st && (mode == 1u || mode == 2u)) { /* ST Z+ / -Z */
                    uint16_t z = reg16_get(s, 30u);
                    if (mode == 2u) { z = (uint16_t)(z - 1u); reg16_set(s, 30u, z); }
                    data_write(s, z, s->data[d5]);
                    if (mode == 1u) reg16_set(s, 30u, (uint16_t)(z + 1u));
                    s->cycles += 2u;
                    return;
                }
                if (!is_st && (mode == 4u || mode == 5u || mode == 6u || mode == 7u)) { /* LPM/ELPM */
                    uint32_t z = reg16_get(s, 30u);
                    uint32_t rampz = (mode >= 6u) ? (uint32_t)s->data[0x20u + IO_RAMPZ] : 0u;
                    uint32_t ba = ((rampz << 16u) | z) % AVR_FLASH_BYTES;
                    s->data[d5] = s->flash[ba];
                    if (mode == 5u || mode == 7u) {
                        uint32_t nz = ((rampz << 16u) | z) + 1u;
                        reg16_set(s, 30u, (uint16_t)(nz & 0xFFFFu));
                        if (mode == 7u) s->data[0x20u + IO_RAMPZ] = (uint8_t)((nz >> 16u) & 0xFFu);
                    }
                    s->cycles += 3u;
                    return;
                }
                if (mode == 9u || mode == 10u) { /* LD/ST Y+ / -Y */
                    uint16_t y = reg16_get(s, 28u);
                    if (mode == 10u) { y = (uint16_t)(y - 1u); reg16_set(s, 28u, y); }
                    if (is_st) data_write(s, y, s->data[d5]);
                    else       s->data[d5] = data_read(s, y);
                    if (mode == 9u) reg16_set(s, 28u, (uint16_t)(y + 1u));
                    s->cycles += 2u;
                    return;
                }
                if (mode == 12u || mode == 13u || mode == 14u) { /* LD/ST X / X+ / -X */
                    uint16_t x = reg16_get(s, 26u);
                    if (mode == 14u) { x = (uint16_t)(x - 1u); reg16_set(s, 26u, x); }
                    if (is_st) data_write(s, x, s->data[d5]);
                    else       s->data[d5] = data_read(s, x);
                    if (mode == 13u) reg16_set(s, 26u, (uint16_t)(x + 1u));
                    s->cycles += 2u;
                    return;
                }
                if (mode == 15u) { /* POP / PUSH */
                    if (is_st) stack_push8(s, s->data[d5]);
                    else       s->data[d5] = stack_pop8(s);
                    s->cycles += 2u;
                    return;
                }
            } else if (sub4 == 4u || sub4 == 5u) {
                uint32_t low4 = op & 0x0Fu;
                if ((op & 0xFE0Eu) == 0x940Cu) { /* JMP k22 */
                    uint16_t lo16 = flash_word(s, s->pc);
                    s->pc = lo16; /* 16-bit word PC on ATmega1280 */
                    s->cycles += 3u;
                    return;
                }
                if ((op & 0xFE0Eu) == 0x940Eu) { /* CALL k22 */
                    uint16_t lo16 = flash_word(s, s->pc);
                    uint32_t ret_pc = (s->pc + 1u) & 0xFFFFu;
                    push_pc(s, ret_pc);
                    s->pc = lo16;
                    s->cycles += 4u;
                    return;
                }
                if (op == 0x9409u) { s->pc = reg16_get(s, 30u); s->cycles += 2u; return; } /* IJMP */
                if (op == 0x9509u) { push_pc(s, s->pc); s->pc = reg16_get(s, 30u); s->cycles += 3u; return; } /* ICALL */
                if (op == 0x9508u) { s->pc = pop_pc(s); s->cycles += 4u; return; } /* RET */
                if (op == 0x9518u) { s->pc = pop_pc(s); sreg_set(s, sreg_get(s) | SREG_I); s->cycles += 4u; return; } /* RETI */
                if (op == 0x95C8u) { s->data[0] = s->flash[reg16_get(s, 30u)]; s->cycles += 3u; return; } /* LPM R0, Z */
                if (op == 0x95D8u) {
                    uint32_t ba = (((uint32_t)s->data[0x20u + IO_RAMPZ] << 16u) | reg16_get(s, 30u)) % AVR_FLASH_BYTES;
                    s->data[0] = s->flash[ba];
                    s->cycles += 3u;
                    return;
                }
                if (op == 0x9588u || op == 0x95A8u) { s->cycles += 1u; return; } /* SLEEP / WDR */
                if (op == 0x9598u) { s->halted = true; s->exit_code = 132; return; } /* BREAK */
                if ((op & 0xFF8Fu) == 0x9408u) { /* BSET */
                    uint8_t bit = (uint8_t)((op >> 4u) & 7u);
                    sreg_set(s, (uint8_t)(sreg_get(s) | (1u << bit)));
                    s->cycles += 1u;
                    return;
                }
                if ((op & 0xFF8Fu) == 0x9488u) { /* BCLR */
                    uint8_t bit = (uint8_t)((op >> 4u) & 7u);
                    sreg_set(s, (uint8_t)(sreg_get(s) & ~(1u << bit)));
                    s->cycles += 1u;
                    return;
                }
                /* Single-register ALU: COM, NEG, SWAP, INC, ASR, LSR, ROR, DEC */
                uint8_t v = s->data[d5];
                uint8_t sr = sreg_get(s);
                if (low4 == 0u) { /* COM */
                    uint8_t r = (uint8_t)~v;
                    s->data[d5] = r;
                    sr = (uint8_t)((sr & ~(SREG_V | SREG_N | SREG_Z | SREG_S)) | SREG_C);
                    if (r == 0u) sr |= SREG_Z;
                    if (r & 0x80u) sr |= SREG_N | SREG_S;
                    sreg_set(s, sr);
                } else if (low4 == 1u) { /* NEG */
                    s->data[d5] = do_sub8(s, 0u, v, 0u, false);
                } else if (low4 == 2u) { /* SWAP */
                    s->data[d5] = (uint8_t)((v << 4u) | (v >> 4u));
                } else if (low4 == 3u) { /* INC */
                    uint8_t r = (uint8_t)(v + 1u);
                    s->data[d5] = r;
                    sr &= (uint8_t)~(SREG_S | SREG_V | SREG_N | SREG_Z);
                    if (r == 0u) sr |= SREG_Z;
                    if (r & 0x80u) sr |= SREG_N;
                    if (v == 0x7Fu) sr |= SREG_V;
                    sreg_set(s, sr);
                    update_s_flag(s);
                } else if (low4 == 5u || low4 == 6u || low4 == 7u) { /* ASR / LSR / ROR */
                    uint8_t old_c = (sr & SREG_C) ? 0x80u : 0u;
                    uint8_t new_c = v & 1u;
                    uint8_t r = (low4 == 5u) ? (uint8_t)((v >> 1u) | (v & 0x80u))
                              : (low4 == 6u) ? (uint8_t)(v >> 1u)
                                             : (uint8_t)((v >> 1u) | old_c);
                    s->data[d5] = r;
                    sr &= (uint8_t)~(SREG_S | SREG_V | SREG_N | SREG_Z | SREG_C);
                    if (new_c) sr |= SREG_C;
                    if (r == 0u) sr |= SREG_Z;
                    if (r & 0x80u) sr |= SREG_N;
                    if (((r & 0x80u) ? 1u : 0u) ^ new_c) sr |= SREG_V;
                    sreg_set(s, sr);
                    update_s_flag(s);
                } else if (low4 == 10u) { /* DEC */
                    uint8_t r = (uint8_t)(v - 1u);
                    s->data[d5] = r;
                    sr &= (uint8_t)~(SREG_S | SREG_V | SREG_N | SREG_Z);
                    if (r == 0u) sr |= SREG_Z;
                    if (r & 0x80u) sr |= SREG_N;
                    if (v == 0x80u) sr |= SREG_V;
                    sreg_set(s, sr);
                    update_s_flag(s);
                } else {
                    s->halted = true; s->exit_code = 132; return;
                }
                s->cycles += 1u;
                return;
            } else if (sub4 == 6u || sub4 == 7u) { /* ADIW / SBIW */
                uint32_t rp = 24u + (((op >> 4u) & 3u) * 2u);
                uint16_t k6 = (uint16_t)((op & 0x0Fu) | (((op >> 6u) & 3u) << 4u));
                uint16_t oldv = reg16_get(s, rp);
                uint16_t res = (sub4 == 6u) ? (uint16_t)(oldv + k6) : (uint16_t)(oldv - k6);
                reg16_set(s, rp, res);
                uint8_t sr = sreg_get(s) & (uint8_t)~(SREG_S | SREG_V | SREG_N | SREG_Z | SREG_C);
                if (res == 0u) sr |= SREG_Z;
                if (res & 0x8000u) sr |= SREG_N;
                if (sub4 == 6u) {
                    if (~oldv & res & 0x8000u) sr |= SREG_V;
                    if (~res & oldv & 0x8000u) sr |= SREG_C;
                } else {
                    if (oldv & ~res & 0x8000u) sr |= SREG_V;
                    if (res & ~oldv & 0x8000u) sr |= SREG_C;
                }
                sreg_set(s, sr);
                update_s_flag(s);
                s->cycles += 2u;
                return;
            } else if (sub4 >= 8u && sub4 <= 11u) { /* CBI, SBIC, SBI, SBIS */
                uint16_t ioa = (uint16_t)(0x20u + ((op >> 3u) & 0x1Fu));
                uint8_t mask = (uint8_t)(1u << (op & 7u));
                if (sub4 == 8u)       { data_write(s, ioa, (uint8_t)(data_read(s, ioa) & ~mask)); s->cycles += 2u; }
                else if (sub4 == 9u)  { do_skip_if(s, (data_read(s, ioa) & mask) == 0u); }
                else if (sub4 == 10u) { data_write(s, ioa, (uint8_t)(data_read(s, ioa) | mask)); s->cycles += 2u; }
                else                  { do_skip_if(s, (data_read(s, ioa) & mask) != 0u); }
                return;
            } else { /* MUL Rd, Rr (0x9C00..0x9FFF) */
                uint16_t prod = (uint16_t)((uint16_t)s->data[d5] * (uint16_t)s->data[r5]);
                reg16_set(s, 0u, prod);
                uint8_t sr = sreg_get(s) & (uint8_t)~(SREG_C | SREG_Z);
                if (prod & 0x8000u) sr |= SREG_C;
                if (prod == 0u) sr |= SREG_Z;
                sreg_set(s, sr);
                s->cycles += 2u;
                return;
            }
            s->halted = true; s->exit_code = 132;
            return;
        }

        case 0xBu: { /* IN / OUT */
            uint16_t ioa = (uint16_t)(0x20u + ((op & 0x0Fu) | (((op >> 9u) & 3u) << 4u)));
            if (op & 0x0800u) data_write(s, ioa, s->data[d5]);
            else              s->data[d5] = data_read(s, ioa);
            s->cycles += 1u;
            return;
        }

        case 0xCu: { /* RJMP k12 */
            int16_t off = (int16_t)((int16_t)(op << 4u) >> 4);
            s->pc = (uint32_t)((int32_t)s->pc + (int32_t)off) & 0xFFFFu;
            s->cycles += 2u;
            return;
        }

        case 0xDu: { /* RCALL k12 */
            int16_t off = (int16_t)((int16_t)(op << 4u) >> 4);
            push_pc(s, s->pc);
            s->pc = (uint32_t)((int32_t)s->pc + (int32_t)off) & 0xFFFFu;
            s->cycles += 3u;
            return;
        }

        case 0xEu: /* LDI Rd, K */
            s->data[d4] = k8;
            s->cycles += 1u;
            return;

        case 0xFu: {
            if ((op & 0x0800u) == 0u) { /* BRBS / BRBC */
                uint8_t bit = (uint8_t)(op & 7u);
                bool want_clear = ((op & 0x0400u) != 0u);
                bool is_set = ((sreg_get(s) & (1u << bit)) != 0u);
                if (want_clear ? !is_set : is_set) {
                    int8_t off = (int8_t)((int8_t)((op >> 3u) << 1u) >> 1);
                    s->pc = (uint32_t)((int32_t)s->pc + (int32_t)off) & 0xFFFFu;
                    s->cycles += 2u;
                } else {
                    s->cycles += 1u;
                }
                return;
            }
            uint32_t sub = (op >> 9u) & 3u;
            uint8_t bit = (uint8_t)(op & 7u);
            if (sub == 0u) { /* BLD */
                if (sreg_get(s) & SREG_T) s->data[d5] |= (uint8_t)(1u << bit);
                else                      s->data[d5] &= (uint8_t)~(1u << bit);
                s->cycles += 1u;
            } else if (sub == 1u) { /* BST */
                uint8_t sr = sreg_get(s);
                if (s->data[d5] & (1u << bit)) sr |= SREG_T; else sr &= (uint8_t)~SREG_T;
                sreg_set(s, sr);
                s->cycles += 1u;
            } else if (sub == 2u) { /* SBRC */
                do_skip_if(s, (s->data[d5] & (1u << bit)) == 0u);
            } else { /* SBRS */
                do_skip_if(s, (s->data[d5] & (1u << bit)) != 0u);
            }
            return;
        }

        default:
            s->halted = true;
            s->exit_code = 132;
            return;
    }
}

int main(int argc, char **argv) {
    bool show_cycles = false;
    uint64_t max_steps = AVR_DEFAULT_MAX_STEPS;
    const char *elf_path = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--cycles") == 0) {
            show_cycles = true;
        } else if (strcmp(argv[i], "--max-steps") == 0 && i + 1 < argc) {
            max_steps = strtoull(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--max-steps=", 12) == 0) {
            max_steps = strtoull(argv[i] + 12, NULL, 0);
        } else if (argv[i][0] != '-') {
            elf_path = argv[i];
        } else {
            fprintf(stderr, "Usage: avr_cycle_sim [--cycles] [--max-steps N] <binary.elf>\n");
            return 2;
        }
    }
    if (!elf_path) {
        fprintf(stderr, "Usage: avr_cycle_sim [--cycles] [--max-steps N] <binary.elf>\n");
        return 2;
    }

    static AvrState st;
    memset(&st, 0, sizeof(st));
    if (!load_elf(&st, elf_path)) return 2;

    while (!st.halted) {
        if (max_steps > 0u && st.insns >= max_steps) {
            fprintf(stderr, "avr_cycle_sim: step limit exceeded (PC=0x%04x)\n", (unsigned)st.pc);
            st.exit_code = 124;
            break;
        }
        avr_step(&st);
    }

    fflush(stdout);
    if (show_cycles) {
        double cpi = (st.insns > 0u) ? ((double)st.cycles / (double)st.insns) : 0.0;
        uint32_t sp_peak = (st.sp_valid && st.sp_init >= st.sp_min)
                           ? (uint32_t)(st.sp_init - st.sp_min) : 0u;
        fprintf(stderr, "CYCLES=%" PRIu64 " INSNS=%" PRIu64 " CPI=%.2f STACK_PEAK=%" PRIu32 "\n",
                st.cycles, st.insns, cpi, sp_peak);
    }
    return st.exit_code & 0xFF;
}
