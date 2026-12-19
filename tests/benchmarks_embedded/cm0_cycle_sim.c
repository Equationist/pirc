/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Self-contained, zero-dependency C99 cycle-accurate ARM Cortex-M0 (ARMv6-M Thumb-1)
 * bare-metal ELF32 simulator with ARM DDI 0432C §3.3.1 instruction timing (single-cycle
 * MULS option, matching RP2040 / nRF51 / STM32F0) and ARM semihosting (BKPT #0xAB).
 *
 * Usage:
 *   cm0_cycle_sim [--cycles] [--max-steps N] <binary.elf>
 *
 * Memory Map:
 *   FLASH : 0x00000000 .. 0x003FFFFF (4 MiB, read/execute; ELF loaded at p_paddr)
 *   SRAM  : 0x20000000 .. 0x203FFFFF (4 MiB, read/write/execute)
 *   PPB   : 0xE0000000 .. 0xE00FFFFF (minimal SysTick + RAZ/WI system control space)
 *
 * Cycle Model (ARM DDI 0432C §3.3.1, single-cycle MULS):
 *   16-bit ALU / shift / MOV (non-PC) / CMP / extend / REV / MULS / NOP / CPS : 1 cycle
 *   LDR / LDRH / LDRB / LDRSH / LDRSB / STR / STRH / STRB                     : 2 cycles
 *   PUSH / POP (no PC) / LDMIA / STMIA                                        : 1 + N cycles
 *   POP {..., PC}                                                             : 4 + N cycles
 *   Untaken Bcc                                                               : 1 cycle
 *   Taken Bcc / B / BX / BLX / MOV PC, Rm / ADD PC, Rm                        : 3 cycles
 *   32-bit BL / MRS / MSR / DSB / DMB / ISB                                   : 4 cycles
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Constants & Memory Map
 * ========================================================================= */

#define FLASH_BASE       0x00000000u
#define FLASH_SIZE       (4u * 1024u * 1024u) /* 4 MiB */

#define SRAM_BASE        0x20000000u
#define SRAM_SIZE        (4u * 1024u * 1024u) /* 4 MiB */

#define PPB_BASE         0xE0000000u
#define PPB_SIZE         0x00100000u

/* SysTick registers in PPB */
#define SYST_CSR_ADDR    0xE000E010u
#define SYST_RVR_ADDR    0xE000E014u
#define SYST_CVR_ADDR    0xE000E018u
#define SYST_CALIB_ADDR  0xE000E01Cu

/* ARM ELF constants */
#define ELF_CLASS_32     1u
#define ELF_DATA_2LSB    1u
#define ELF_EM_ARM       40u
#define ELF_PT_LOAD      1u

/* ARM Semihosting constants */
#define SEMI_SYS_WRITEC         0x03u
#define SEMI_SYS_WRITE0         0x04u
#define SEMI_SYS_EXIT           0x18u
#define SEMI_SYS_EXIT_EXTENDED  0x20u
#define SEMI_ADP_STOPPED_APP    0x00020026u

/* Default execution step guard (0 = unlimited) */
#define DEFAULT_MAX_STEPS       UINT64_C(500000000)

/* =========================================================================
 * CPU & System State
 * ========================================================================= */

typedef struct {
    uint32_t r[16];     /* r0..r12, r13=SP, r14=LR, r15=PC */
    bool     flag_n;    /* APSR.N */
    bool     flag_z;    /* APSR.Z */
    bool     flag_c;    /* APSR.C */
    bool     flag_v;    /* APSR.V */

    uint32_t primask;   /* bit 0 */
    uint32_t control;   /* bits 1:0 */
    uint32_t psp;       /* Process Stack Pointer */

    uint32_t vec_base;  /* Vector table base address */
    bool     in_fault;  /* Double-fault guard */

    /* Minimal SysTick state */
    uint32_t syst_csr;
    uint32_t syst_rvr;
    uint32_t syst_cvr;
    uint64_t syst_start_cycle;

    /* Counters */
    uint64_t cycles;
    uint64_t insns;

    /* Exit state */
    bool     halted;
    int      exit_code;

    /* Memory backing stores */
    uint8_t *flash;
    uint8_t *sram;
} Cm0State;

/* =========================================================================
 * Little-Endian Byte Helpers
 * ========================================================================= */

static inline uint16_t buf_rd16(const uint8_t *p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8u));
}

static inline uint32_t buf_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8u)
         | ((uint32_t)p[2] << 16u)
         | ((uint32_t)p[3] << 24u);
}

static inline void buf_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static inline void buf_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

/* =========================================================================
 * Memory Bus (ARMv6-M Strict Alignment)
 * ========================================================================= */

static bool mem_read8(const Cm0State *s, uint32_t addr, uint8_t *out) {
    if (addr < FLASH_SIZE) {
        *out = s->flash[addr];
        return true;
    }
    if (addr >= SRAM_BASE && (addr - SRAM_BASE) < SRAM_SIZE) {
        *out = s->sram[addr - SRAM_BASE];
        return true;
    }
    return false;
}

static bool mem_write8(Cm0State *s, uint32_t addr, uint8_t val) {
    if (addr >= SRAM_BASE && (addr - SRAM_BASE) < SRAM_SIZE) {
        s->sram[addr - SRAM_BASE] = val;
        return true;
    }
    return false;
}

static bool mem_read16(const Cm0State *s, uint32_t addr, uint16_t *out) {
    if ((addr & 1u) != 0u) return false;
    if (addr <= FLASH_SIZE - 2u) {
        *out = buf_rd16(&s->flash[addr]);
        return true;
    }
    if (addr >= SRAM_BASE && (addr - SRAM_BASE) <= SRAM_SIZE - 2u) {
        *out = buf_rd16(&s->sram[addr - SRAM_BASE]);
        return true;
    }
    return false;
}

static bool mem_write16(Cm0State *s, uint32_t addr, uint16_t val) {
    if ((addr & 1u) != 0u) return false;
    if (addr >= SRAM_BASE && (addr - SRAM_BASE) <= SRAM_SIZE - 2u) {
        buf_wr16(&s->sram[addr - SRAM_BASE], val);
        return true;
    }
    return false;
}

static bool mem_read32(const Cm0State *s, uint32_t addr, uint32_t *out) {
    if ((addr & 3u) != 0u) return false;
    if (addr <= FLASH_SIZE - 4u) {
        *out = buf_rd32(&s->flash[addr]);
        return true;
    }
    if (addr >= SRAM_BASE && (addr - SRAM_BASE) <= SRAM_SIZE - 4u) {
        *out = buf_rd32(&s->sram[addr - SRAM_BASE]);
        return true;
    }
    if (addr >= PPB_BASE && (addr - PPB_BASE) <= PPB_SIZE - 4u) {
        switch (addr) {
            case SYST_CSR_ADDR:
                *out = s->syst_csr;
                return true;
            case SYST_RVR_ADDR:
                *out = s->syst_rvr & 0x00FFFFFFu;
                return true;
            case SYST_CVR_ADDR:
                if ((s->syst_csr & 1u) != 0u && s->syst_rvr != 0u) {
                    uint64_t elapsed = s->cycles - s->syst_start_cycle;
                    uint64_t mod = (uint64_t)(s->syst_rvr & 0x00FFFFFFu) + 1u;
                    uint64_t rem = elapsed % mod;
                    uint32_t cvr = (rem == 0u)
                                 ? (s->syst_rvr & 0x00FFFFFFu)
                                 : (uint32_t)(mod - rem);
                    *out = cvr;
                } else {
                    *out = s->syst_cvr & 0x00FFFFFFu;
                }
                return true;
            case SYST_CALIB_ADDR:
                *out = 0xC0000000u; /* NOREF | SKEW */
                return true;
            default:
                *out = 0u;
                return true;
        }
    }
    return false;
}

static bool mem_write32(Cm0State *s, uint32_t addr, uint32_t val) {
    if ((addr & 3u) != 0u) return false;
    if (addr >= SRAM_BASE && (addr - SRAM_BASE) <= SRAM_SIZE - 4u) {
        buf_wr32(&s->sram[addr - SRAM_BASE], val);
        return true;
    }
    if (addr >= PPB_BASE && (addr - PPB_BASE) <= PPB_SIZE - 4u) {
        switch (addr) {
            case SYST_CSR_ADDR:
                s->syst_csr = val & 0x00000007u;
                if ((val & 1u) != 0u) {
                    s->syst_start_cycle = s->cycles;
                }
                return true;
            case SYST_RVR_ADDR:
                s->syst_rvr = val & 0x00FFFFFFu;
                return true;
            case SYST_CVR_ADDR:
                s->syst_cvr = 0u;
                s->syst_start_cycle = s->cycles;
                s->syst_csr &= ~0x00010000u;
                return true;
            default:
                return true;
        }
    }
    return false;
}

/* =========================================================================
 * ELF32 Loader
 * ========================================================================= */

static bool elf_load(Cm0State *s, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "cm0_cycle_sim: cannot open '%s': %s\n", path, strerror(errno));
        return false;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "cm0_cycle_sim: fseek failed on '%s'\n", path);
        fclose(fp);
        return false;
    }
    long fsz_long = ftell(fp);
    if (fsz_long < 52) {
        fprintf(stderr, "cm0_cycle_sim: '%s' is too small to be an ELF32 binary\n", path);
        fclose(fp);
        return false;
    }
    size_t fsz = (size_t)fsz_long;
    rewind(fp);

    uint8_t *buf = (uint8_t *)malloc(fsz);
    if (!buf) {
        fprintf(stderr, "cm0_cycle_sim: out of memory reading '%s'\n", path);
        fclose(fp);
        return false;
    }
    if (fread(buf, 1u, fsz, fp) != fsz) {
        fprintf(stderr, "cm0_cycle_sim: short read on '%s'\n", path);
        free(buf);
        fclose(fp);
        return false;
    }
    fclose(fp);

    /* Validate ELF32 little-endian ARM header */
    if (buf[0] != 0x7Fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        fprintf(stderr, "cm0_cycle_sim: '%s' is not an ELF file\n", path);
        free(buf);
        return false;
    }
    if (buf[4] != ELF_CLASS_32 || buf[5] != ELF_DATA_2LSB) {
        fprintf(stderr, "cm0_cycle_sim: '%s' must be ELF32 little-endian\n", path);
        free(buf);
        return false;
    }
    uint16_t e_machine   = buf_rd16(&buf[18]);
    uint32_t e_phoff     = buf_rd32(&buf[28]);
    uint16_t e_phentsize = buf_rd16(&buf[42]);
    uint16_t e_phnum     = buf_rd16(&buf[44]);

    if (e_machine != ELF_EM_ARM) {
        fprintf(stderr, "cm0_cycle_sim: '%s' has e_machine=%u (expected EM_ARM=40)\n",
                path, (unsigned)e_machine);
        free(buf);
        return false;
    }
    if (e_phnum == 0u || e_phentsize < 32u) {
        fprintf(stderr, "cm0_cycle_sim: '%s' has invalid program header table\n", path);
        free(buf);
        return false;
    }
    if ((uint64_t)e_phoff + (uint64_t)e_phnum * (uint64_t)e_phentsize > (uint64_t)fsz) {
        fprintf(stderr, "cm0_cycle_sim: '%s' program headers exceed file size\n", path);
        free(buf);
        return false;
    }

    bool     have_vec_base = false;
    uint32_t lowest_load   = 0xFFFFFFFFu;
    bool     loaded_any    = false;

    for (uint32_t i = 0u; i < (uint32_t)e_phnum; ++i) {
        const uint8_t *ph = &buf[e_phoff + i * (uint32_t)e_phentsize];
        uint32_t p_type   = buf_rd32(&ph[0]);
        uint32_t p_offset = buf_rd32(&ph[4]);
        uint32_t p_vaddr  = buf_rd32(&ph[8]);
        uint32_t p_paddr  = buf_rd32(&ph[12]);
        uint32_t p_filesz = buf_rd32(&ph[16]);
        uint32_t p_memsz  = buf_rd32(&ph[20]);

        if (p_type != ELF_PT_LOAD) continue;
        if (p_filesz > 0u && ((uint64_t)p_offset + (uint64_t)p_filesz > (uint64_t)fsz)) {
            fprintf(stderr, "cm0_cycle_sim: PT_LOAD[%u] exceeds file bounds\n", i);
            free(buf);
            return false;
        }

        /* Bare-metal Cortex-M ELFs place .data LMA in Flash via p_paddr */
        uint32_t load_addr = p_paddr;
        if (load_addr == 0u && p_vaddr >= SRAM_BASE) {
            load_addr = p_vaddr;
        }

        if (p_filesz > 0u) {
            uint8_t *dst = NULL;
            if (load_addr < FLASH_SIZE && (uint64_t)load_addr + (uint64_t)p_filesz <= (uint64_t)FLASH_SIZE) {
                dst = &s->flash[load_addr];
            } else if (load_addr >= SRAM_BASE &&
                       (uint64_t)(load_addr - SRAM_BASE) + (uint64_t)p_filesz <= (uint64_t)SRAM_SIZE) {
                dst = &s->sram[load_addr - SRAM_BASE];
            } else {
                fprintf(stderr,
                        "cm0_cycle_sim: PT_LOAD[%u] at 0x%08" PRIx32 " (filesz=0x%" PRIx32 ") out of Flash/SRAM\n",
                        i, load_addr, p_filesz);
                free(buf);
                return false;
            }
            memcpy(dst, &buf[p_offset], p_filesz);
            loaded_any = true;
            if (!have_vec_base || load_addr < lowest_load) {
                lowest_load = load_addr;
                have_vec_base = true;
            }
        }

        /* Validate runtime VMA extent for .bss / NOLOAD segments */
        if (p_memsz > 0u) {
            bool vma_in_flash = (p_vaddr < FLASH_SIZE &&
                                 (uint64_t)p_vaddr + (uint64_t)p_memsz <= (uint64_t)FLASH_SIZE);
            bool vma_in_sram  = (p_vaddr >= SRAM_BASE &&
                                 (uint64_t)(p_vaddr - SRAM_BASE) + (uint64_t)p_memsz <= (uint64_t)SRAM_SIZE);
            if (!vma_in_flash && !vma_in_sram) {
                fprintf(stderr,
                        "cm0_cycle_sim: PT_LOAD[%u] VMA 0x%08" PRIx32 " (memsz=0x%" PRIx32 ") out of Flash/SRAM\n",
                        i, p_vaddr, p_memsz);
                free(buf);
                return false;
            }
        }
    }

    free(buf);

    if (!loaded_any) {
        fprintf(stderr, "cm0_cycle_sim: '%s' contains no loadable PT_LOAD segments\n", path);
        return false;
    }

    s->vec_base = have_vec_base ? lowest_load : FLASH_BASE;
    return true;
}

/* =========================================================================
 * ALU, Flag, Condition, and Fault Helpers
 * ========================================================================= */

static inline uint32_t popcount16(uint32_t x) {
    uint32_t c = 0u;
    while (x != 0u) {
        x &= (x - 1u);
        c++;
    }
    return c;
}

static inline uint32_t add_with_carry(uint32_t x, uint32_t y, uint32_t cin,
                                      bool *cout, bool *vout) {
    uint64_t usum = (uint64_t)x + (uint64_t)y + (uint64_t)cin;
    uint32_t res  = (uint32_t)usum;
    *cout = (usum >> 32u) != 0u;
    *vout = (((~(x ^ y)) & (x ^ res)) >> 31u) != 0u;
    return res;
}

static inline void set_nz(Cm0State *s, uint32_t res) {
    s->flag_n = (res >> 31u) != 0u;
    s->flag_z = (res == 0u);
}

static inline void set_nzcv(Cm0State *s, uint32_t res, bool c, bool v) {
    s->flag_n = (res >> 31u) != 0u;
    s->flag_z = (res == 0u);
    s->flag_c = c;
    s->flag_v = v;
}

static inline bool cond_passed(const Cm0State *s, uint32_t cond) {
    switch (cond & 0xFu) {
        case 0x0u: return s->flag_z;                               /* EQ */
        case 0x1u: return !s->flag_z;                              /* NE */
        case 0x2u: return s->flag_c;                               /* CS / HS */
        case 0x3u: return !s->flag_c;                              /* CC / LO */
        case 0x4u: return s->flag_n;                               /* MI */
        case 0x5u: return !s->flag_n;                              /* PL */
        case 0x6u: return s->flag_v;                               /* VS */
        case 0x7u: return !s->flag_v;                              /* VC */
        case 0x8u: return s->flag_c && !s->flag_z;                 /* HI */
        case 0x9u: return !s->flag_c || s->flag_z;                 /* LS */
        case 0xAu: return s->flag_n == s->flag_v;                  /* GE */
        case 0xBu: return s->flag_n != s->flag_v;                  /* LT */
        case 0xCu: return !s->flag_z && (s->flag_n == s->flag_v);  /* GT */
        case 0xDu: return s->flag_z || (s->flag_n != s->flag_v);   /* LE */
        default:   return false;
    }
}

static void raise_hardfault(Cm0State *s) {
    if (s->in_fault) {
        s->halted = true;
        s->exit_code = 132;
        return;
    }
    uint32_t vec = 0u;
    if (mem_read32(s, s->vec_base + 12u, &vec) && (vec & ~1u) != 0u) {
        s->in_fault = true;
        s->r[14] = 0xFFFFFFF9u;
        s->r[15] = vec & ~1u;
        s->cycles += 15u; /* Cortex-M0 exception entry latency */
    } else {
        s->halted = true;
        s->exit_code = 132;
    }
}

static void raise_svcall(Cm0State *s) {
    uint32_t vec = 0u;
    if (mem_read32(s, s->vec_base + 44u, &vec) && (vec & ~1u) != 0u) {
        s->r[14] = 0xFFFFFFF9u;
        s->r[15] = vec & ~1u;
        s->cycles += 15u;
    } else {
        raise_hardfault(s);
    }
}

/* =========================================================================
 * ARM Semihosting (BKPT #0xAB)
 * ========================================================================= */

static void handle_semihosting(Cm0State *s, uint32_t pc) {
    uint32_t op  = s->r[0];
    uint32_t arg = s->r[1];

    switch (op) {
        case SEMI_SYS_EXIT_EXTENDED: {
            uint32_t reason = 0u;
            uint32_t subcode = 1u;
            if (mem_read32(s, arg, &reason) && mem_read32(s, arg + 4u, &subcode)) {
                (void)reason;
                s->exit_code = (int)(subcode & 0xFFu);
            } else {
                s->exit_code = 1;
            }
            s->halted = true;
            return;
        }
        case SEMI_SYS_EXIT: {
            s->exit_code = (arg == SEMI_ADP_STOPPED_APP) ? 0 : 1;
            s->halted = true;
            return;
        }
        case SEMI_SYS_WRITEC: {
            uint8_t ch = 0u;
            if (!mem_read8(s, arg, &ch)) {
                raise_hardfault(s);
                return;
            }
            (void)fputc((int)ch, stdout);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }
        case SEMI_SYS_WRITE0: {
            uint32_t addr = arg;
            for (uint32_t count = 0u; count < SRAM_SIZE + FLASH_SIZE; ++count) {
                uint8_t ch = 0u;
                if (!mem_read8(s, addr, &ch)) {
                    raise_hardfault(s);
                    return;
                }
                if (ch == 0u) break;
                (void)fputc((int)ch, stdout);
                addr++;
            }
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }
        default:
            fprintf(stderr, "cm0_cycle_sim: unsupported semihosting op 0x%" PRIx32 " at PC=0x%08" PRIx32 "\n",
                    op, pc);
            raise_hardfault(s);
            return;
    }
}

/* =========================================================================
 * 32-bit Thumb-2 Instructions Present in ARMv6-M
 * ========================================================================= */

static void exec_thumb32(Cm0State *s, uint32_t pc, uint32_t hw1) {
    uint16_t hw2_raw = 0u;
    if (!mem_read16(s, pc + 2u, &hw2_raw)) {
        raise_hardfault(s);
        return;
    }
    uint32_t hw2 = hw2_raw;

    /* ARMv6-M only defines 32-bit encodings under hw1[15:11] == 0b11110 */
    if ((hw1 & 0xF800u) != 0xF000u) {
        raise_hardfault(s);
        return;
    }

    /* BL label (T1): hw1 = 11110 S imm10, hw2 = 11 J1 1 J2 imm11 */
    if ((hw2 & 0xD000u) == 0xD000u) {
        uint32_t bit_s = (hw1 >> 10u) & 1u;
        uint32_t imm10 = hw1 & 0x3FFu;
        uint32_t j1    = (hw2 >> 13u) & 1u;
        uint32_t j2    = (hw2 >> 11u) & 1u;
        uint32_t imm11 = hw2 & 0x7FFu;
        uint32_t i1    = (~(j1 ^ bit_s)) & 1u;
        uint32_t i2    = (~(j2 ^ bit_s)) & 1u;
        uint32_t imm32 = (bit_s << 24u) | (i1 << 23u) | (i2 << 22u)
                       | (imm10 << 12u) | (imm11 << 1u);
        if (bit_s != 0u) {
            imm32 |= 0xFE000000u;
        }
        s->r[14] = (pc + 4u) | 1u;
        s->r[15] = (pc + 4u) + imm32;
        s->cycles += 4u;
        return;
    }

    /* MSR <spec_reg>, Rn (T1): hw1 = 11110 011100 0 Rn, hw2 = 1000 1000 SYSm */
    if ((hw1 & 0xFFF0u) == 0xF380u && (hw2 & 0xFF00u) == 0x8800u) {
        uint32_t rn   = hw1 & 0xFu;
        uint32_t sysm = hw2 & 0xFFu;
        uint32_t val  = (rn == 15u) ? (pc + 4u) : s->r[rn];
        switch (sysm) {
            case 0u: case 1u: case 2u: case 3u: /* APSR / IAPSR / EAPSR / XPSR */
                s->flag_n = ((val >> 31u) & 1u) != 0u;
                s->flag_z = ((val >> 30u) & 1u) != 0u;
                s->flag_c = ((val >> 29u) & 1u) != 0u;
                s->flag_v = ((val >> 28u) & 1u) != 0u;
                break;
            case 8u: /* MSP */
                s->r[13] = val & ~3u;
                break;
            case 9u: /* PSP */
                s->psp = val & ~3u;
                break;
            case 16u: /* PRIMASK */
                s->primask = val & 1u;
                break;
            case 20u: /* CONTROL */
                s->control = val & 3u;
                break;
            default:
                /* Other SYSm fields ignored on ARMv6-M */
                break;
        }
        s->r[15] = pc + 4u;
        s->cycles += 4u;
        return;
    }

    /* MRS Rd, <spec_reg> (T1): hw1 = 11110 011111 0 1111 (0xF3EF), hw2 = 1000 Rd SYSm */
    if (hw1 == 0xF3EFu && (hw2 & 0xF000u) == 0x8000u) {
        uint32_t rd   = (hw2 >> 8u) & 0xFu;
        uint32_t sysm = hw2 & 0xFFu;
        uint32_t val  = 0u;
        switch (sysm) {
            case 0u: case 1u: case 2u: case 3u: /* APSR / IAPSR / EAPSR / XPSR */
                val = ((uint32_t)s->flag_n << 31u)
                    | ((uint32_t)s->flag_z << 30u)
                    | ((uint32_t)s->flag_c << 29u)
                    | ((uint32_t)s->flag_v << 28u);
                break;
            case 5u: case 6u: case 7u: /* IPSR / EPSR / IEPSR (Thread mode reads 0) */
                val = 0u;
                break;
            case 8u: /* MSP */
                val = s->r[13];
                break;
            case 9u: /* PSP */
                val = s->psp;
                break;
            case 16u: /* PRIMASK */
                val = s->primask & 1u;
                break;
            case 20u: /* CONTROL */
                val = s->control & 3u;
                break;
            default:
                val = 0u;
                break;
        }
        if (rd < 13u || rd == 14u) {
            s->r[rd] = val;
        } else if (rd == 13u) {
            s->r[13] = val & ~3u;
        }
        s->r[15] = pc + 4u;
        s->cycles += 4u;
        return;
    }

    /* DSB / DMB / ISB: hw1 = 0xF3BF, hw2 = 1000 1111 0100/0101/0110 option[3:0] */
    if (hw1 == 0xF3BFu && (hw2 & 0xFF80u) == 0x8F00u) {
        uint32_t sub = (hw2 >> 4u) & 0xFu;
        if (sub == 4u || sub == 5u || sub == 6u) {
            s->r[15] = pc + 4u;
            s->cycles += 4u;
            return;
        }
    }

    /* UDF.W (hw1 = 0xF7Fx, hw2 = 0xAxxx) or any other undefined 32-bit encoding */
    raise_hardfault(s);
}

/* =========================================================================
 * Single Instruction Step (ARMv6-M Thumb-1)
 * ========================================================================= */

static void cm0_step(Cm0State *s) {
    uint32_t pc = s->r[15];
    uint16_t hw1_raw = 0u;
    if (!mem_read16(s, pc, &hw1_raw)) {
        raise_hardfault(s);
        return;
    }

    uint32_t insn = hw1_raw;
    s->insns++;

    /* 32-bit Thumb-2 prefix: hw1[15:11] in {0b11101, 0b11110, 0b11111} */
    if (insn >= 0xE800u) {
        exec_thumb32(s, pc, insn);
        return;
    }

    uint32_t top5 = insn >> 11u;
    switch (top5) {
        /* 00000: LSLS Rd, Rm, #imm5 (imm5==0 -> MOVS Rd, Rm) */
        case 0x00u: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rm   = (insn >> 3u) & 7u;
            uint32_t rd   = insn & 7u;
            uint32_t val  = s->r[rm];
            uint32_t res;
            if (imm5 == 0u) {
                res = val;
            } else {
                s->flag_c = ((val >> (32u - imm5)) & 1u) != 0u;
                res = val << imm5;
            }
            s->r[rd] = res;
            set_nz(s, res);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 00001: LSRS Rd, Rm, #imm5 (imm5==0 -> shift by 32) */
        case 0x01u: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rm   = (insn >> 3u) & 7u;
            uint32_t rd   = insn & 7u;
            uint32_t val  = s->r[rm];
            uint32_t res;
            if (imm5 == 0u) {
                s->flag_c = (val >> 31u) != 0u;
                res = 0u;
            } else {
                s->flag_c = ((val >> (imm5 - 1u)) & 1u) != 0u;
                res = val >> imm5;
            }
            s->r[rd] = res;
            set_nz(s, res);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 00010: ASRS Rd, Rm, #imm5 (imm5==0 -> shift by 32) */
        case 0x02u: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rm   = (insn >> 3u) & 7u;
            uint32_t rd   = insn & 7u;
            uint32_t val  = s->r[rm];
            uint32_t res;
            if (imm5 == 0u) {
                bool neg = (val >> 31u) != 0u;
                s->flag_c = neg;
                res = neg ? 0xFFFFFFFFu : 0u;
            } else {
                s->flag_c = ((val >> (imm5 - 1u)) & 1u) != 0u;
                res = (val >> imm5) | (((val & 0x80000000u) != 0u) ? (~0u << (32u - imm5)) : 0u);
            }
            s->r[rd] = res;
            set_nz(s, res);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 00011: ADDS/SUBS (3-reg or 3-bit imm) */
        case 0x03u: {
            uint32_t subop = (insn >> 9u) & 3u;
            uint32_t field = (insn >> 6u) & 7u;
            uint32_t rn    = (insn >> 3u) & 7u;
            uint32_t rd    = insn & 7u;
            uint32_t a     = s->r[rn];
            uint32_t b     = ((subop & 2u) != 0u) ? field : s->r[field];
            bool c = false, v = false;
            uint32_t res = ((subop & 1u) != 0u)
                         ? add_with_carry(a, ~b, 1u, &c, &v)
                         : add_with_carry(a, b, 0u, &c, &v);
            s->r[rd] = res;
            set_nzcv(s, res, c, v);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 00100: MOVS Rd, #imm8 */
        case 0x04u: {
            uint32_t rd   = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            s->r[rd] = imm8;
            set_nz(s, imm8);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 00101: CMP Rn, #imm8 */
        case 0x05u: {
            uint32_t rn   = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            bool c = false, v = false;
            uint32_t res = add_with_carry(s->r[rn], ~imm8, 1u, &c, &v);
            set_nzcv(s, res, c, v);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 00110: ADDS Rdn, #imm8 */
        case 0x06u: {
            uint32_t rdn  = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            bool c = false, v = false;
            uint32_t res = add_with_carry(s->r[rdn], imm8, 0u, &c, &v);
            s->r[rdn] = res;
            set_nzcv(s, res, c, v);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 00111: SUBS Rdn, #imm8 */
        case 0x07u: {
            uint32_t rdn  = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            bool c = false, v = false;
            uint32_t res = add_with_carry(s->r[rdn], ~imm8, 1u, &c, &v);
            s->r[rdn] = res;
            set_nzcv(s, res, c, v);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 01000: Data-processing (010000) and Special data / BX / BLX (010001) */
        case 0x08u: {
            if ((insn & 0x0400u) == 0u) {
                /* 010000: 16 ALU data-processing ops */
                uint32_t op  = (insn >> 6u) & 0xFu;
                uint32_t rm  = (insn >> 3u) & 7u;
                uint32_t rdn = insn & 7u;
                uint32_t a   = s->r[rdn];
                uint32_t b   = s->r[rm];
                uint32_t res = 0u;
                bool c = false, v = false;

                switch (op) {
                    case 0x0u: /* ANDS */
                        res = a & b;
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    case 0x1u: /* EORS */
                        res = a ^ b;
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    case 0x2u: { /* LSLS reg */
                        uint32_t sh = b & 0xFFu;
                        if (sh == 0u) {
                            res = a;
                        } else if (sh < 32u) {
                            s->flag_c = ((a >> (32u - sh)) & 1u) != 0u;
                            res = a << sh;
                        } else if (sh == 32u) {
                            s->flag_c = (a & 1u) != 0u;
                            res = 0u;
                        } else {
                            s->flag_c = false;
                            res = 0u;
                        }
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    }
                    case 0x3u: { /* LSRS reg */
                        uint32_t sh = b & 0xFFu;
                        if (sh == 0u) {
                            res = a;
                        } else if (sh < 32u) {
                            s->flag_c = ((a >> (sh - 1u)) & 1u) != 0u;
                            res = a >> sh;
                        } else if (sh == 32u) {
                            s->flag_c = (a >> 31u) != 0u;
                            res = 0u;
                        } else {
                            s->flag_c = false;
                            res = 0u;
                        }
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    }
                    case 0x4u: { /* ASRS reg */
                        uint32_t sh = b & 0xFFu;
                        if (sh == 0u) {
                            res = a;
                        } else if (sh < 32u) {
                            s->flag_c = ((a >> (sh - 1u)) & 1u) != 0u;
                            res = (a >> sh) | (((a & 0x80000000u) != 0u) ? (~0u << (32u - sh)) : 0u);
                        } else {
                            bool neg = (a >> 31u) != 0u;
                            s->flag_c = neg;
                            res = neg ? 0xFFFFFFFFu : 0u;
                        }
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    }
                    case 0x5u: /* ADCS */
                        res = add_with_carry(a, b, s->flag_c ? 1u : 0u, &c, &v);
                        s->r[rdn] = res;
                        set_nzcv(s, res, c, v);
                        break;
                    case 0x6u: /* SBCS */
                        res = add_with_carry(a, ~b, s->flag_c ? 1u : 0u, &c, &v);
                        s->r[rdn] = res;
                        set_nzcv(s, res, c, v);
                        break;
                    case 0x7u: { /* RORS */
                        uint32_t sh = b & 0xFFu;
                        if (sh == 0u) {
                            res = a;
                        } else {
                            uint32_t m = sh & 31u;
                            if (m == 0u) {
                                res = a;
                                s->flag_c = (a >> 31u) != 0u;
                            } else {
                                res = (a >> m) | (a << (32u - m));
                                s->flag_c = (res >> 31u) != 0u;
                            }
                        }
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    }
                    case 0x8u: /* TST */
                        set_nz(s, a & b);
                        break;
                    case 0x9u: /* RSBS Rd, Rn, #0 */
                        res = add_with_carry(0u, ~b, 1u, &c, &v);
                        s->r[rdn] = res;
                        set_nzcv(s, res, c, v);
                        break;
                    case 0xAu: /* CMP */
                        res = add_with_carry(a, ~b, 1u, &c, &v);
                        set_nzcv(s, res, c, v);
                        break;
                    case 0xBu: /* CMN */
                        res = add_with_carry(a, b, 0u, &c, &v);
                        set_nzcv(s, res, c, v);
                        break;
                    case 0xCu: /* ORRS */
                        res = a | b;
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    case 0xDu: /* MULS (single-cycle Cortex-M0 option) */
                        res = a * b;
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    case 0xEu: /* BICS */
                        res = a & ~b;
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    case 0xFu: /* MVNS */
                        res = ~b;
                        s->r[rdn] = res;
                        set_nz(s, res);
                        break;
                    default:
                        break;
                }
                s->r[15] = pc + 2u;
                s->cycles += 1u;
                return;
            }

            /* 010001: Special data instructions and branch/exchange */
            uint32_t sub = (insn >> 8u) & 3u;
            if (sub == 3u) {
                /* BX / BLX */
                if ((insn & 7u) != 0u) {
                    raise_hardfault(s);
                    return;
                }
                uint32_t rm     = (insn >> 3u) & 0xFu;
                bool     is_blx = ((insn >> 7u) & 1u) != 0u;
                uint32_t target = (rm == 15u) ? (pc + 4u) : s->r[rm];
                if (is_blx) {
                    s->r[14] = (pc + 2u) | 1u;
                }
                if ((target & 1u) == 0u) {
                    raise_hardfault(s);
                    return;
                }
                s->r[15] = target & ~1u;
                s->cycles += 3u;
                return;
            }

            uint32_t rdn = ((insn >> 4u) & 8u) | (insn & 7u);
            uint32_t rm  = (insn >> 3u) & 0xFu;
            uint32_t a   = (rdn == 15u) ? (pc + 4u) : s->r[rdn];
            uint32_t b   = (rm == 15u) ? (pc + 4u) : s->r[rm];

            if (sub == 0u) {
                /* ADD Rdn, Rm (no flags) */
                uint32_t res = a + b;
                if (rdn == 15u) {
                    s->r[15] = res & ~1u;
                    s->cycles += 3u;
                } else {
                    s->r[rdn] = (rdn == 13u) ? (res & ~3u) : res;
                    s->r[15] = pc + 2u;
                    s->cycles += 1u;
                }
                return;
            }
            if (sub == 1u) {
                /* CMP Rn, Rm (high registers) */
                bool c = false, v = false;
                uint32_t res = add_with_carry(a, ~b, 1u, &c, &v);
                set_nzcv(s, res, c, v);
                s->r[15] = pc + 2u;
                s->cycles += 1u;
                return;
            }
            /* sub == 2u: MOV Rd, Rm (no flags) */
            if (rdn == 15u) {
                s->r[15] = b & ~1u;
                s->cycles += 3u;
            } else {
                s->r[rdn] = (rdn == 13u) ? (b & ~3u) : b;
                s->r[15] = pc + 2u;
                s->cycles += 1u;
            }
            return;
        }

        /* 01001: LDR Rt, [PC, #imm8*4] */
        case 0x09u: {
            uint32_t rt   = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            uint32_t addr = ((pc + 4u) & ~3u) + (imm8 << 2u);
            uint32_t val  = 0u;
            if (!mem_read32(s, addr, &val)) {
                raise_hardfault(s);
                return;
            }
            s->r[rt] = val;
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 01010 & 01011: Load/Store register offset */
        case 0x0Au:
        case 0x0Bu: {
            uint32_t op   = (insn >> 9u) & 7u;
            uint32_t rm   = (insn >> 6u) & 7u;
            uint32_t rn   = (insn >> 3u) & 7u;
            uint32_t rt   = insn & 7u;
            uint32_t addr = s->r[rn] + s->r[rm];
            bool ok = false;

            switch (op) {
                case 0u: /* STR */
                    ok = mem_write32(s, addr, s->r[rt]);
                    break;
                case 1u: /* STRH */
                    ok = mem_write16(s, addr, (uint16_t)(s->r[rt] & 0xFFFFu));
                    break;
                case 2u: /* STRB */
                    ok = mem_write8(s, addr, (uint8_t)(s->r[rt] & 0xFFu));
                    break;
                case 3u: { /* LDRSB */
                    uint8_t b8 = 0u;
                    ok = mem_read8(s, addr, &b8);
                    if (ok) {
                        uint32_t v = b8;
                        s->r[rt] = ((v & 0x80u) != 0u) ? (v | 0xFFFFFF00u) : v;
                    }
                    break;
                }
                case 4u: { /* LDR */
                    uint32_t v = 0u;
                    ok = mem_read32(s, addr, &v);
                    if (ok) s->r[rt] = v;
                    break;
                }
                case 5u: { /* LDRH */
                    uint16_t h16 = 0u;
                    ok = mem_read16(s, addr, &h16);
                    if (ok) s->r[rt] = h16;
                    break;
                }
                case 6u: { /* LDRB */
                    uint8_t b8 = 0u;
                    ok = mem_read8(s, addr, &b8);
                    if (ok) s->r[rt] = b8;
                    break;
                }
                case 7u: { /* LDRSH */
                    uint16_t h16 = 0u;
                    ok = mem_read16(s, addr, &h16);
                    if (ok) {
                        uint32_t v = h16;
                        s->r[rt] = ((v & 0x8000u) != 0u) ? (v | 0xFFFF0000u) : v;
                    }
                    break;
                }
                default:
                    break;
            }
            if (!ok) {
                raise_hardfault(s);
                return;
            }
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 01100: STR Rt, [Rn, #imm5*4] */
        case 0x0Cu: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rn   = (insn >> 3u) & 7u;
            uint32_t rt   = insn & 7u;
            if (!mem_write32(s, s->r[rn] + (imm5 << 2u), s->r[rt])) {
                raise_hardfault(s);
                return;
            }
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 01101: LDR Rt, [Rn, #imm5*4] */
        case 0x0Du: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rn   = (insn >> 3u) & 7u;
            uint32_t rt   = insn & 7u;
            uint32_t val  = 0u;
            if (!mem_read32(s, s->r[rn] + (imm5 << 2u), &val)) {
                raise_hardfault(s);
                return;
            }
            s->r[rt] = val;
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 01110: STRB Rt, [Rn, #imm5] */
        case 0x0Eu: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rn   = (insn >> 3u) & 7u;
            uint32_t rt   = insn & 7u;
            if (!mem_write8(s, s->r[rn] + imm5, (uint8_t)(s->r[rt] & 0xFFu))) {
                raise_hardfault(s);
                return;
            }
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 01111: LDRB Rt, [Rn, #imm5] */
        case 0x0Fu: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rn   = (insn >> 3u) & 7u;
            uint32_t rt   = insn & 7u;
            uint8_t  b8   = 0u;
            if (!mem_read8(s, s->r[rn] + imm5, &b8)) {
                raise_hardfault(s);
                return;
            }
            s->r[rt] = b8;
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 10000: STRH Rt, [Rn, #imm5*2] */
        case 0x10u: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rn   = (insn >> 3u) & 7u;
            uint32_t rt   = insn & 7u;
            if (!mem_write16(s, s->r[rn] + (imm5 << 1u), (uint16_t)(s->r[rt] & 0xFFFFu))) {
                raise_hardfault(s);
                return;
            }
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 10001: LDRH Rt, [Rn, #imm5*2] */
        case 0x11u: {
            uint32_t imm5 = (insn >> 6u) & 0x1Fu;
            uint32_t rn   = (insn >> 3u) & 7u;
            uint32_t rt   = insn & 7u;
            uint16_t h16  = 0u;
            if (!mem_read16(s, s->r[rn] + (imm5 << 1u), &h16)) {
                raise_hardfault(s);
                return;
            }
            s->r[rt] = h16;
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 10010: STR Rt, [SP, #imm8*4] */
        case 0x12u: {
            uint32_t rt   = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            if (!mem_write32(s, s->r[13] + (imm8 << 2u), s->r[rt])) {
                raise_hardfault(s);
                return;
            }
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 10011: LDR Rt, [SP, #imm8*4] */
        case 0x13u: {
            uint32_t rt   = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            uint32_t val  = 0u;
            if (!mem_read32(s, s->r[13] + (imm8 << 2u), &val)) {
                raise_hardfault(s);
                return;
            }
            s->r[rt] = val;
            s->r[15] = pc + 2u;
            s->cycles += 2u;
            return;
        }

        /* 10100: ADR (ADD Rd, PC, #imm8*4) */
        case 0x14u: {
            uint32_t rd   = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            s->r[rd] = ((pc + 4u) & ~3u) + (imm8 << 2u);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 10101: ADD Rd, SP, #imm8*4 */
        case 0x15u: {
            uint32_t rd   = (insn >> 8u) & 7u;
            uint32_t imm8 = insn & 0xFFu;
            s->r[rd] = s->r[13] + (imm8 << 2u);
            s->r[15] = pc + 2u;
            s->cycles += 1u;
            return;
        }

        /* 10110 & 10111: Miscellaneous 16-bit instructions */
        case 0x16u:
        case 0x17u: {
            uint32_t op8 = (insn >> 8u) & 0xFu;
            switch (op8) {
                case 0x0u: {
                    /* ADD/SUB SP, #imm7*4 */
                    uint32_t imm = (insn & 0x7Fu) << 2u;
                    if ((insn & 0x0080u) != 0u) {
                        s->r[13] = (s->r[13] - imm) & ~3u;
                    } else {
                        s->r[13] = (s->r[13] + imm) & ~3u;
                    }
                    s->r[15] = pc + 2u;
                    s->cycles += 1u;
                    return;
                }
                case 0x2u: {
                    /* SXTH / SXTB / UXTH / UXTB */
                    uint32_t ext = (insn >> 6u) & 3u;
                    uint32_t rm  = (insn >> 3u) & 7u;
                    uint32_t rd  = insn & 7u;
                    uint32_t v   = s->r[rm];
                    if (ext == 0u) {        /* SXTH */
                        v &= 0xFFFFu;
                        s->r[rd] = ((v & 0x8000u) != 0u) ? (v | 0xFFFF0000u) : v;
                    } else if (ext == 1u) { /* SXTB */
                        v &= 0xFFu;
                        s->r[rd] = ((v & 0x80u) != 0u) ? (v | 0xFFFFFF00u) : v;
                    } else if (ext == 2u) { /* UXTH */
                        s->r[rd] = v & 0xFFFFu;
                    } else {                /* UXTB */
                        s->r[rd] = v & 0xFFu;
                    }
                    s->r[15] = pc + 2u;
                    s->cycles += 1u;
                    return;
                }
                case 0x4u:
                case 0x5u: {
                    /* PUSH {reglist[, LR]} */
                    uint32_t reglist = insn & 0xFFu;
                    uint32_t push_lr = (insn >> 8u) & 1u;
                    uint32_t n = popcount16(reglist) + push_lr;
                    if (n == 0u) {
                        raise_hardfault(s);
                        return;
                    }
                    uint32_t new_sp = s->r[13] - 4u * n;
                    uint32_t addr   = new_sp;
                    for (uint32_t reg = 0u; reg < 8u; ++reg) {
                        if (((reglist >> reg) & 1u) != 0u) {
                            if (!mem_write32(s, addr, s->r[reg])) {
                                raise_hardfault(s);
                                return;
                            }
                            addr += 4u;
                        }
                    }
                    if (push_lr != 0u) {
                        if (!mem_write32(s, addr, s->r[14])) {
                            raise_hardfault(s);
                            return;
                        }
                    }
                    s->r[13] = new_sp & ~3u;
                    s->r[15] = pc + 2u;
                    s->cycles += 1u + n;
                    return;
                }
                case 0x6u: {
                    /* CPSIE / CPSID: 1011 0110 011 im 0 a i f */
                    if ((insn & 0xFFE8u) == 0xB660u) {
                        if ((insn & 2u) != 0u) {
                            s->primask = (insn >> 4u) & 1u;
                        }
                        s->r[15] = pc + 2u;
                        s->cycles += 1u;
                        return;
                    }
                    raise_hardfault(s);
                    return;
                }
                case 0xAu: {
                    /* REV / REV16 / REVSH */
                    uint32_t revop = (insn >> 6u) & 3u;
                    uint32_t rm    = (insn >> 3u) & 7u;
                    uint32_t rd    = insn & 7u;
                    uint32_t v     = s->r[rm];
                    if (revop == 0u) {        /* REV */
                        s->r[rd] = ((v & 0x000000FFu) << 24u)
                                 | ((v & 0x0000FF00u) << 8u)
                                 | ((v & 0x00FF0000u) >> 8u)
                                 | ((v & 0xFF000000u) >> 24u);
                    } else if (revop == 1u) { /* REV16 */
                        s->r[rd] = ((v & 0x00FF0000u) << 8u)
                                 | ((v & 0xFF000000u) >> 8u)
                                 | ((v & 0x000000FFu) << 8u)
                                 | ((v & 0x0000FF00u) >> 8u);
                    } else if (revop == 3u) { /* REVSH */
                        uint32_t lo16 = ((v & 0x00FFu) << 8u) | ((v >> 8u) & 0x00FFu);
                        s->r[rd] = ((lo16 & 0x8000u) != 0u) ? (lo16 | 0xFFFF0000u) : lo16;
                    } else {
                        raise_hardfault(s);
                        return;
                    }
                    s->r[15] = pc + 2u;
                    s->cycles += 1u;
                    return;
                }
                case 0xCu:
                case 0xDu: {
                    /* POP {reglist[, PC]} */
                    uint32_t reglist = insn & 0xFFu;
                    uint32_t pop_pc  = (insn >> 8u) & 1u;
                    uint32_t n = popcount16(reglist) + pop_pc;
                    if (n == 0u) {
                        raise_hardfault(s);
                        return;
                    }
                    uint32_t addr = s->r[13];
                    for (uint32_t reg = 0u; reg < 8u; ++reg) {
                        if (((reglist >> reg) & 1u) != 0u) {
                            uint32_t val = 0u;
                            if (!mem_read32(s, addr, &val)) {
                                raise_hardfault(s);
                                return;
                            }
                            s->r[reg] = val;
                            addr += 4u;
                        }
                    }
                    if (pop_pc != 0u) {
                        uint32_t new_pc = 0u;
                        if (!mem_read32(s, addr, &new_pc)) {
                            raise_hardfault(s);
                            return;
                        }
                        addr += 4u;
                        s->r[13] = addr & ~3u;
                        if ((new_pc & 1u) == 0u) {
                            raise_hardfault(s);
                            return;
                        }
                        s->r[15] = new_pc & ~1u;
                        s->cycles += 4u + n;
                    } else {
                        s->r[13] = addr & ~3u;
                        s->r[15] = pc + 2u;
                        s->cycles += 1u + n;
                    }
                    return;
                }
                case 0xEu: {
                    /* BKPT #imm8 */
                    uint32_t imm8 = insn & 0xFFu;
                    if (imm8 == 0xABu) {
                        handle_semihosting(s, pc);
                    } else {
                        raise_hardfault(s);
                    }
                    return;
                }
                case 0xFu: {
                    /* Hints: NOP / YIELD / WFE / WFI / SEV (opB == 0) */
                    if ((insn & 0x000Fu) == 0u) {
                        s->r[15] = pc + 2u;
                        s->cycles += 1u;
                        return;
                    }
                    raise_hardfault(s);
                    return;
                }
                default:
                    raise_hardfault(s);
                    return;
            }
        }

        /* 11000: STMIA Rn!, {reglist} */
        case 0x18u: {
            uint32_t rn      = (insn >> 8u) & 7u;
            uint32_t reglist = insn & 0xFFu;
            uint32_t n       = popcount16(reglist);
            if (n == 0u) {
                raise_hardfault(s);
                return;
            }
            uint32_t addr = s->r[rn];
            for (uint32_t reg = 0u; reg < 8u; ++reg) {
                if (((reglist >> reg) & 1u) != 0u) {
                    if (!mem_write32(s, addr, s->r[reg])) {
                        raise_hardfault(s);
                        return;
                    }
                    addr += 4u;
                }
            }
            s->r[rn] = addr;
            s->r[15] = pc + 2u;
            s->cycles += 1u + n;
            return;
        }

        /* 11001: LDMIA Rn[!], {reglist} */
        case 0x19u: {
            uint32_t rn      = (insn >> 8u) & 7u;
            uint32_t reglist = insn & 0xFFu;
            uint32_t n       = popcount16(reglist);
            if (n == 0u) {
                raise_hardfault(s);
                return;
            }
            uint32_t addr = s->r[rn];
            for (uint32_t reg = 0u; reg < 8u; ++reg) {
                if (((reglist >> reg) & 1u) != 0u) {
                    uint32_t val = 0u;
                    if (!mem_read32(s, addr, &val)) {
                        raise_hardfault(s);
                        return;
                    }
                    s->r[reg] = val;
                    addr += 4u;
                }
            }
            /* ARMv6-M rule: writeback only if Rn is NOT in reglist */
            if (((reglist >> rn) & 1u) == 0u) {
                s->r[rn] = addr;
            }
            s->r[15] = pc + 2u;
            s->cycles += 1u + n;
            return;
        }

        /* 11010 & 11011: B<cond>, UDF, SVC */
        case 0x1Au:
        case 0x1Bu: {
            uint32_t cond = (insn >> 8u) & 0xFu;
            if (cond == 0xEu) {
                /* UDF #imm8 */
                raise_hardfault(s);
                return;
            }
            if (cond == 0xFu) {
                /* SVC #imm8 */
                raise_svcall(s);
                return;
            }
            if (cond_passed(s, cond)) {
                uint32_t imm8 = insn & 0xFFu;
                uint32_t uoff = (((imm8 & 0x80u) != 0u) ? (imm8 | 0xFFFFFF00u) : imm8) << 1u;
                s->r[15] = (pc + 4u) + uoff;
                s->cycles += 3u;
            } else {
                s->r[15] = pc + 2u;
                s->cycles += 1u;
            }
            return;
        }

        /* 11100: B label (unconditional 11-bit offset) */
        case 0x1Cu: {
            uint32_t imm11 = insn & 0x7FFu;
            uint32_t uoff  = (((imm11 & 0x400u) != 0u) ? (imm11 | 0xFFFFF800u) : imm11) << 1u;
            s->r[15] = (pc + 4u) + uoff;
            s->cycles += 3u;
            return;
        }

        default:
            raise_hardfault(s);
            return;
    }
}

/* =========================================================================
 * CLI Entry Point
 * ========================================================================= */

static void print_usage(FILE *out) {
    fprintf(out, "Usage: cm0_cycle_sim [--cycles] [--max-steps N] <binary.elf>\n");
}

static bool parse_u64(const char *str, uint64_t *out) {
    if (!str || *str == '\0' || *str == '-') return false;
    errno = 0;
    char *end = NULL;
    unsigned long long val = strtoull(str, &end, 0);
    if (errno != 0 || end == str || *end != '\0') return false;
    *out = (uint64_t)val;
    return true;
}

int main(int argc, char **argv) {
    bool        show_cycles = false;
    uint64_t    max_steps   = DEFAULT_MAX_STEPS;
    const char *elf_path    = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--cycles") == 0) {
            show_cycles = true;
        } else if (strcmp(argv[i], "--max-steps") == 0) {
            if (i + 1 >= argc || !parse_u64(argv[i + 1], &max_steps)) {
                fprintf(stderr, "cm0_cycle_sim: invalid argument for --max-steps\n");
                return 2;
            }
            i++;
        } else if (strncmp(argv[i], "--max-steps=", 12u) == 0) {
            if (!parse_u64(argv[i] + 12, &max_steps)) {
                fprintf(stderr, "cm0_cycle_sim: invalid argument for --max-steps\n");
                return 2;
            }
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "cm0_cycle_sim: unknown option '%s'\n", argv[i]);
            print_usage(stderr);
            return 2;
        } else if (!elf_path) {
            elf_path = argv[i];
        } else {
            fprintf(stderr, "cm0_cycle_sim: unexpected extra argument '%s'\n", argv[i]);
            print_usage(stderr);
            return 2;
        }
    }

    if (!elf_path) {
        print_usage(stderr);
        return 2;
    }

    Cm0State st;
    memset(&st, 0, sizeof(st));
    st.flash = (uint8_t *)calloc(1u, FLASH_SIZE);
    st.sram  = (uint8_t *)calloc(1u, SRAM_SIZE);
    if (!st.flash || !st.sram) {
        fprintf(stderr, "cm0_cycle_sim: out of memory allocating Flash/SRAM\n");
        free(st.flash);
        free(st.sram);
        return 1;
    }

    if (!elf_load(&st, elf_path)) {
        free(st.flash);
        free(st.sram);
        return 1;
    }

    /* Cortex-M0 Reset Sequence: SP = vec[0], PC = vec[1] & ~1, LR = 0xFFFFFFFF */
    uint32_t init_sp = 0u;
    uint32_t init_pc = 0u;
    if (!mem_read32(&st, st.vec_base + 0u, &init_sp) ||
        !mem_read32(&st, st.vec_base + 4u, &init_pc)) {
        fprintf(stderr, "cm0_cycle_sim: cannot read reset vector at 0x%08" PRIx32 "\n", st.vec_base);
        free(st.flash);
        free(st.sram);
        return 1;
    }
    st.r[13] = init_sp & ~3u;
    st.r[14] = 0xFFFFFFFFu;
    st.r[15] = init_pc & ~1u;
    uint32_t sp_init = st.r[13];
    uint32_t sp_min  = sp_init;

    /* Main execution loop */
    uint64_t steps = 0u;
    while (!st.halted) {
        if (max_steps != 0u && steps >= max_steps) {
            fprintf(stderr, "cm0_cycle_sim: exceeded --max-steps %" PRIu64 " at PC=0x%08" PRIx32 "\n",
                    max_steps, st.r[15]);
            st.exit_code = 124;
            break;
        }
        cm0_step(&st);
        if (st.r[13] < sp_min && st.r[13] >= 0x20000000u) sp_min = st.r[13];
        steps++;
    }

    (void)fflush(stdout);

    if (show_cycles) {
        double cpi = (st.insns > 0u) ? ((double)st.cycles / (double)st.insns) : 0.0;
        uint32_t sp_peak = (sp_init >= sp_min) ? (sp_init - sp_min) : 0u;
        fprintf(stderr, "CYCLES=%" PRIu64 " INSNS=%" PRIu64 " CPI=%.2f STACK_PEAK=%" PRIu32 "\n",
                st.cycles, st.insns, cpi, sp_peak);
    }

    free(st.flash);
    free(st.sram);
    return st.exit_code;
}
