/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Exact C99 TI MSP430 ELF32 CPU Simulator for live differential verification.
 *   - 64 KiB unified Von Neumann address space (0x0000..0xFFFF)
 *   - MMIO 0x0020 (write): stdout putchar
 *   - MMIO 0x0022 (write): exit(code & 0xFF)
 *   - Illegal opcode (0x0000 / invalid): exit(132) (matches PIR trap / SIGILL)
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR_C 0x0001u
#define SR_Z 0x0002u
#define SR_N 0x0004u
#define SR_V 0x0100u

static uint8_t  mem[65536];
static uint16_t reg[16];

static uint16_t rd16_raw(uint16_t a) {
    a &= 0xFFFEu;
    return (uint16_t)((uint16_t)mem[a] | ((uint16_t)mem[(uint16_t)(a + 1u)] << 8u));
}

static uint16_t rd_mem(uint16_t a, int bw) {
    if (bw) return mem[a];
    return rd16_raw(a);
}

static void wr_mem(uint16_t a, uint16_t v, int bw) {
    if (a == 0x0020u) {
        fputc((int)(v & 0xFFu), stdout);
        fflush(stdout);
        return;
    }
    if (a == 0x0022u) {
        fflush(stdout);
        exit((int)(v & 0xFFu));
    }
    if (bw) {
        mem[a] = (uint8_t)(v & 0xFFu);
    } else {
        a &= 0xFFFEu;
        mem[a] = (uint8_t)(v & 0xFFu);
        mem[(uint16_t)(a + 1u)] = (uint8_t)((v >> 8u) & 0xFFu);
    }
}

static uint16_t fetch16(void) {
    uint16_t v = rd16_raw(reg[0]);
    reg[0] = (uint16_t)(reg[0] + 2u);
    return v;
}

static uint16_t read_src(int r, int as, int bw, bool *out_is_mem, uint16_t *out_ea) {
    *out_is_mem = false;
    *out_ea = 0u;
    if (r == 3) {
        static const uint16_t CG3[4] = { 0u, 1u, 2u, 0xFFFFu };
        return bw ? (CG3[as] & 0xFFu) : CG3[as];
    }
    if (r == 2) {
        if (as == 0) return bw ? (reg[2] & 0xFFu) : reg[2];
        if (as == 1) {
            uint16_t ea = fetch16();
            *out_is_mem = true; *out_ea = ea;
            return rd_mem(ea, bw);
        }
        if (as == 2) return 4u;
        return 8u;
    }
    if (as == 0) {
        return bw ? (reg[r] & 0xFFu) : reg[r];
    }
    if (as == 1) {
        uint16_t off = fetch16();
        uint16_t ea  = (uint16_t)(reg[r] + off);
        *out_is_mem = true; *out_ea = ea;
        return rd_mem(ea, bw);
    }
    if (as == 2) {
        uint16_t ea = reg[r];
        *out_is_mem = true; *out_ea = ea;
        return rd_mem(ea, bw);
    }
    /* as == 3 */
    if (r == 0) {
        uint16_t imm = fetch16();
        return bw ? (imm & 0xFFu) : imm;
    }
    uint16_t ea = reg[r];
    uint16_t step = (bw && r != 1) ? 1u : 2u;
    reg[r] = (uint16_t)(reg[r] + step);
    *out_is_mem = true; *out_ea = ea;
    return rd_mem(ea, bw);
}

static void set_nz(uint16_t res, int bw) {
    uint16_t mask = bw ? 0xFFu : 0xFFFFu;
    uint16_t sign = bw ? 0x80u : 0x8000u;
    res &= mask;
    reg[2] &= (uint16_t)~(SR_N | SR_Z);
    if (res == 0u) reg[2] |= SR_Z;
    if (res & sign) reg[2] |= SR_N;
}

static uint16_t do_add(uint16_t a, uint16_t b, uint16_t cin, int bw) {
    uint32_t mask = bw ? 0xFFu : 0xFFFFu;
    uint32_t sign = bw ? 0x80u : 0x8000u;
    a &= (uint16_t)mask;
    b &= (uint16_t)mask;
    uint32_t sum = (uint32_t)a + (uint32_t)b + (uint32_t)cin;
    uint16_t res = (uint16_t)(sum & mask);
    reg[2] &= (uint16_t)~(SR_C | SR_Z | SR_N | SR_V);
    if (sum > mask) reg[2] |= SR_C;
    if (res == 0u)  reg[2] |= SR_Z;
    if (res & sign) reg[2] |= SR_N;
    if (((~(a ^ b)) & (a ^ res)) & sign) reg[2] |= SR_V;
    return res;
}

static uint16_t load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "msp430_sim: cannot open %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1u, (size_t)fsz, f) != (size_t)fsz) {
        fprintf(stderr, "msp430_sim: read error\n"); exit(2);
    }
    fclose(f);

    if (fsz < 52 || buf[0] != 0x7F || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        fprintf(stderr, "msp430_sim: not an ELF file\n"); exit(2);
    }
    uint32_t e_entry, e_phoff;
    uint16_t e_phentsize, e_phnum;
    memcpy(&e_entry, buf + 24, 4);
    memcpy(&e_phoff, buf + 28, 4);
    memcpy(&e_phentsize, buf + 42, 2);
    memcpy(&e_phnum, buf + 44, 2);

    memset(mem, 0, sizeof(mem));
    for (uint16_t i = 0u; i < e_phnum; ++i) {
        uint32_t off = e_phoff + (uint32_t)i * (uint32_t)e_phentsize;
        uint32_t p_type, p_offset, p_vaddr, p_filesz, p_memsz;
        memcpy(&p_type,   buf + off + 0,  4);
        memcpy(&p_offset, buf + off + 4,  4);
        memcpy(&p_vaddr,  buf + off + 8,  4);
        memcpy(&p_filesz, buf + off + 16, 4);
        memcpy(&p_memsz,  buf + off + 20, 4);
        if (p_type != 1u || p_memsz == 0u) continue;
        if (p_vaddr + p_memsz > 65536u) {
            fprintf(stderr, "msp430_sim: segment 0x%x+0x%x out of 64KiB\n", p_vaddr, p_memsz);
            exit(2);
        }
        if (p_filesz > 0u) memcpy(mem + p_vaddr, buf + p_offset, p_filesz);
    }
    free(buf);
    return (uint16_t)e_entry;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: msp430_sim <elf>\n"); return 2; }
    memset(reg, 0, sizeof(reg));
    reg[0] = load_elf(argv[1]);
    reg[1] = 0xFE00u;

    for (uint64_t step = 0u; step < UINT64_C(50000000); ++step) {
        uint16_t ins = fetch16();
        if (ins == 0x0000u) return 132; /* PIR trap */

        uint16_t top = (ins >> 12u) & 0xFu;
        if (top == 1u) {
            /* Format II: single-operand */
            int op = (ins >> 7u) & 7;
            int bw = (ins >> 6u) & 1;
            int as = (ins >> 4u) & 3;
            int r  = ins & 15;
            bool is_mem = false;
            uint16_t ea = 0u;
            uint16_t v = read_src(r, as, bw, &is_mem, &ea);
            if (op == 0) { /* RRC */
                uint16_t old_c = (reg[2] & SR_C) ? 1u : 0u;
                uint16_t new_c = v & 1u;
                uint16_t res = (uint16_t)((v >> 1u) | (old_c << (bw ? 7u : 15u)));
                reg[2] &= (uint16_t)~(SR_C | SR_V);
                if (new_c) reg[2] |= SR_C;
                set_nz(res, bw);
                if (is_mem) wr_mem(ea, res, bw); else if (r != 3) reg[r] = bw ? (res & 0xFFu) : res;
            } else if (op == 1) { /* SWPB */
                uint16_t res = (uint16_t)(((v & 0xFFu) << 8u) | ((v >> 8u) & 0xFFu));
                if (is_mem) wr_mem(ea, res, 0); else if (r != 3) reg[r] = res;
            } else if (op == 2) { /* RRA */
                uint16_t new_c = v & 1u;
                uint16_t msb = v & (bw ? 0x80u : 0x8000u);
                uint16_t res = (uint16_t)((v >> 1u) | msb);
                reg[2] &= (uint16_t)~(SR_C | SR_V);
                if (new_c) reg[2] |= SR_C;
                set_nz(res, bw);
                if (is_mem) wr_mem(ea, res, bw); else if (r != 3) reg[r] = bw ? (res & 0xFFu) : res;
            } else if (op == 3) { /* SXT */
                uint16_t res = (uint16_t)(int16_t)(int8_t)(v & 0xFFu);
                reg[2] &= (uint16_t)~(SR_C | SR_V);
                set_nz(res, 0);
                if (res != 0u) reg[2] |= SR_C;
                if (is_mem) wr_mem(ea, res, 0); else if (r != 3) reg[r] = res;
            } else if (op == 4) { /* PUSH */
                reg[1] = (uint16_t)(reg[1] - 2u);
                wr_mem(reg[1], bw ? (v & 0xFFu) : v, 0);
            } else if (op == 5) { /* CALL */
                reg[1] = (uint16_t)(reg[1] - 2u);
                wr_mem(reg[1], reg[0], 0);
                reg[0] = v;
            } else if (op == 6) { /* RETI */
                reg[2] = rd16_raw(reg[1]); reg[1] = (uint16_t)(reg[1] + 2u);
                reg[0] = rd16_raw(reg[1]); reg[1] = (uint16_t)(reg[1] + 2u);
            } else {
                return 132;
            }
        } else if (top == 2u || top == 3u) {
            /* Format III: jumps */
            int cond = (ins >> 10u) & 7;
            int16_t off = (int16_t)((int16_t)(ins << 6u) >> 6);
            int take = 0;
            int c = (reg[2] & SR_C) != 0u;
            int z = (reg[2] & SR_Z) != 0u;
            int n = (reg[2] & SR_N) != 0u;
            int v = (reg[2] & SR_V) != 0u;
            switch (cond) {
                case 0: take = !z; break;
                case 1: take = z; break;
                case 2: take = !c; break;
                case 3: take = c; break;
                case 4: take = n; break;
                case 5: take = (n == v); break;
                case 6: take = (n != v); break;
                case 7: take = 1; break;
            }
            if (take) reg[0] = (uint16_t)(reg[0] + (uint16_t)(off * 2));
        } else if (top >= 4u) {
            /* Format I: dual-operand */
            int sr = (ins >> 8u) & 15;
            int ad = (ins >> 7u) & 1;
            int bw = (ins >> 6u) & 1;
            int as = (ins >> 4u) & 3;
            int dr = ins & 15;
            bool src_mem = false;
            uint16_t src_ea = 0u;
            uint16_t src = read_src(sr, as, bw, &src_mem, &src_ea);
            uint16_t dst_ea = 0u;
            uint16_t dst = 0u;
            if (ad == 1) {
                uint16_t off = fetch16();
                dst_ea = (dr == 2) ? off : (uint16_t)(reg[dr] + off);
                if (top != 4u) dst = rd_mem(dst_ea, bw);
            } else {
                dst = bw ? (reg[dr] & 0xFFu) : reg[dr];
            }
            uint16_t res = 0u;
            bool write_dst = true;
            switch (top) {
                case 4u: res = src; break; /* MOV */
                case 5u: res = do_add(dst, src, 0u, bw); break; /* ADD */
                case 6u: res = do_add(dst, src, (reg[2] & SR_C) ? 1u : 0u, bw); break; /* ADDC */
                case 7u: res = do_add(dst, (uint16_t)~src, (reg[2] & SR_C) ? 1u : 0u, bw); break; /* SUBC */
                case 8u: res = do_add(dst, (uint16_t)~src, 1u, bw); break; /* SUB */
                case 9u: (void)do_add(dst, (uint16_t)~src, 1u, bw); write_dst = false; break; /* CMP */
                case 11u: { /* BIT */
                    uint16_t r = (uint16_t)(dst & src);
                    reg[2] &= (uint16_t)~(SR_C | SR_V);
                    set_nz(r, bw);
                    if (r != 0u) reg[2] |= SR_C;
                    write_dst = false;
                    break;
                }
                case 12u: res = (uint16_t)(dst & ~src); break; /* BIC */
                case 13u: res = (uint16_t)(dst | src);  break; /* BIS */
                case 14u: { /* XOR */
                    uint16_t sign = bw ? 0x80u : 0x8000u;
                    res = (uint16_t)(dst ^ src);
                    reg[2] &= (uint16_t)~(SR_C | SR_V);
                    set_nz(res, bw);
                    if ((res & (bw ? 0xFFu : 0xFFFFu)) != 0u) reg[2] |= SR_C;
                    if ((dst & sign) && (src & sign)) reg[2] |= SR_V;
                    break;
                }
                case 15u: { /* AND */
                    res = (uint16_t)(dst & src);
                    reg[2] &= (uint16_t)~(SR_C | SR_V);
                    set_nz(res, bw);
                    if ((res & (bw ? 0xFFu : 0xFFFFu)) != 0u) reg[2] |= SR_C;
                    break;
                }
                default: return 132;
            }
            if (write_dst) {
                if (ad == 1) wr_mem(dst_ea, res, bw);
                else if (dr != 3) reg[dr] = bw ? (res & 0xFFu) : res;
            }
        } else {
            return 132;
        }
    }
    fprintf(stderr, "msp430_sim: cycle limit exceeded (PC=0x%04x)\n", reg[0]);
    return 124;
}
