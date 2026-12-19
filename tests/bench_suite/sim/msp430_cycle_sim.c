/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Exact C99 TI MSP430 ELF32 Cycle-Accurate CPU Simulator (TI SLAU144J §3.4.4).
 *   - 64 KiB unified Von Neumann address space (0x0000..0xFFFF)
 *   - MMIO 0x0020 (write): stdout putchar
 *   - MMIO 0x0022 (write): halt with exit(code & 0xFF)
 *   - Illegal opcode (0x0000 / invalid): exit(132) (matches PIR trap / SIGILL)
 *   - Exact TI MSP430 CPU cycle counts for Format I, II, and III instructions
 *   - Peak stack byte tracking
 *
 * Usage:
 *   msp430_cycle_sim [--cycles] [--max-steps N] <binary.elf>
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR_C 0x0001u
#define SR_Z 0x0002u
#define SR_N 0x0004u
#define SR_V 0x0100u

#define MSP_DEFAULT_MAX_STEPS UINT64_C(200000000)

typedef struct {
    uint8_t  mem[65536];
    uint16_t reg[16];
    uint64_t cycles;
    uint64_t insns;
    uint16_t sp_init;
    uint16_t sp_min;
    bool     sp_valid;
    bool     halted;
    int      exit_code;
} MspState;

static uint16_t rd16_raw(const MspState *s, uint16_t a) {
    a &= 0xFFFEu;
    return (uint16_t)((uint16_t)s->mem[a] | ((uint16_t)s->mem[(uint16_t)(a + 1u)] << 8u));
}

static uint16_t rd_mem(const MspState *s, uint16_t a, int bw) {
    if (bw) return s->mem[a];
    return rd16_raw(s, a);
}

static void wr_mem(MspState *s, uint16_t a, uint16_t v, int bw) {
    if (a == 0x0020u) {
        fputc((int)(v & 0xFFu), stdout);
        return;
    }
    if (a == 0x0022u) {
        s->halted = true;
        s->exit_code = (int)(v & 0xFFu);
        return;
    }
    if (bw) {
        s->mem[a] = (uint8_t)(v & 0xFFu);
    } else {
        a &= 0xFFFEu;
        s->mem[a] = (uint8_t)(v & 0xFFu);
        s->mem[(uint16_t)(a + 1u)] = (uint8_t)((v >> 8u) & 0xFFu);
    }
}

static uint16_t fetch16(MspState *s) {
    uint16_t v = rd16_raw(s, s->reg[0]);
    s->reg[0] = (uint16_t)(s->reg[0] + 2u);
    return v;
}

/* Source addressing class per TI SLAU144J Table 3-15 / 3-16:
 *   0 = Rn or constant generator (CG)
 *   1 = @Rn or @Rn+ (non-CG, non-PC)
 *   2 = #N immediate (@PC+)
 *   3 = x(Rn) / EDE / &EDE (indexed, symbolic, absolute)
 */
static int src_mode_class(int r, int as) {
    if (r == 3) return 0;
    if (r == 2) {
        if (as == 1) return 3; /* &EDE absolute */
        return 0;              /* SR or CG #4 / #8 */
    }
    if (as == 0) return 0;
    if (as == 1) return 3;
    if (as == 2) return 1;
    /* as == 3 */
    if (r == 0) return 2; /* #N immediate */
    return 1;             /* @Rn+ */
}

static uint64_t fmt1_cycles(int sr, int as, int ad, bool writes_pc) {
    int sm = src_mode_class(sr, as);
    if (ad == 0) {
        if (sm == 0) return writes_pc ? 2u : 1u;
        if (sm == 1) return writes_pc ? 3u : 2u;
        if (sm == 2) return writes_pc ? 3u : 2u;
        return 3u; /* sm == 3: x(Rn)/EDE/&EDE -> Rm or PC = 3 cycles */
    }
    /* ad == 1: dst is x(Rn)/EDE/&EDE */
    if (sm == 0) return 4u;
    if (sm == 1) return 5u;
    if (sm == 2) return 5u;
    return 6u;
}

static uint64_t fmt2_cycles(int op, int r, int as) {
    int sm = src_mode_class(r, as);
    if (op <= 3) { /* RRC, SWPB, RRA, SXT */
        if (sm == 0) return 1u;
        if (sm == 1 || sm == 2) return 3u;
        return 4u;
    }
    if (op == 4) { /* PUSH */
        if (sm == 0) return 3u;
        if (sm == 1 || sm == 2) return 4u;
        return 5u;
    }
    if (op == 5) { /* CALL */
        if (sm == 0) return 4u;
        if (as == 2 && r != 2 && r != 3) return 4u; /* CALL @Rn = 4 cycles */
        return 5u; /* CALL @Rn+, #N, x(Rn), EDE, &EDE = 5 cycles */
    }
    return 5u; /* RETI */
}

static uint16_t read_src(MspState *s, int r, int as, int bw, bool *out_is_mem, uint16_t *out_ea) {
    *out_is_mem = false;
    *out_ea = 0u;
    if (r == 3) {
        static const uint16_t CG3[4] = { 0u, 1u, 2u, 0xFFFFu };
        return bw ? (CG3[as] & 0xFFu) : CG3[as];
    }
    if (r == 2) {
        if (as == 0) return bw ? (s->reg[2] & 0xFFu) : s->reg[2];
        if (as == 1) {
            uint16_t ea = fetch16(s);
            *out_is_mem = true; *out_ea = ea;
            return rd_mem(s, ea, bw);
        }
        if (as == 2) return 4u;
        return 8u;
    }
    if (as == 0) {
        return bw ? (s->reg[r] & 0xFFu) : s->reg[r];
    }
    if (as == 1) {
        uint16_t off = fetch16(s);
        uint16_t ea  = (uint16_t)(s->reg[r] + off);
        *out_is_mem = true; *out_ea = ea;
        return rd_mem(s, ea, bw);
    }
    if (as == 2) {
        uint16_t ea = s->reg[r];
        *out_is_mem = true; *out_ea = ea;
        return rd_mem(s, ea, bw);
    }
    /* as == 3 */
    if (r == 0) {
        uint16_t imm = fetch16(s);
        return bw ? (imm & 0xFFu) : imm;
    }
    uint16_t ea = s->reg[r];
    uint16_t step = (bw && r != 1) ? 1u : 2u;
    s->reg[r] = (uint16_t)(s->reg[r] + step);
    *out_is_mem = true; *out_ea = ea;
    return rd_mem(s, ea, bw);
}

static void set_nz(MspState *s, uint16_t res, int bw) {
    uint16_t mask = bw ? 0xFFu : 0xFFFFu;
    uint16_t sign = bw ? 0x80u : 0x8000u;
    res &= mask;
    s->reg[2] &= (uint16_t)~(SR_N | SR_Z);
    if (res == 0u) s->reg[2] |= SR_Z;
    if (res & sign) s->reg[2] |= SR_N;
}

static uint16_t do_add(MspState *s, uint16_t a, uint16_t b, uint16_t cin, int bw) {
    uint32_t mask = bw ? 0xFFu : 0xFFFFu;
    uint32_t sign = bw ? 0x80u : 0x8000u;
    a &= (uint16_t)mask;
    b &= (uint16_t)mask;
    uint32_t sum = (uint32_t)a + (uint32_t)b + (uint32_t)cin;
    uint16_t res = (uint16_t)(sum & mask);
    s->reg[2] &= (uint16_t)~(SR_C | SR_Z | SR_N | SR_V);
    if (sum > mask) s->reg[2] |= SR_C;
    if (res == 0u)  s->reg[2] |= SR_Z;
    if (res & sign) s->reg[2] |= SR_N;
    if (((~(a ^ b)) & (a ^ res)) & sign) s->reg[2] |= SR_V;
    return res;
}

static bool load_elf(MspState *s, const char *path, uint16_t *entry_out) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "msp430_cycle_sim: cannot open %s\n", path); return false; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 52) { fclose(f); fprintf(stderr, "msp430_cycle_sim: file too small\n"); return false; }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1u, (size_t)fsz, f) != (size_t)fsz) {
        free(buf); fclose(f); fprintf(stderr, "msp430_cycle_sim: read error\n"); return false;
    }
    fclose(f);

    if (buf[0] != 0x7F || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        free(buf); fprintf(stderr, "msp430_cycle_sim: not an ELF file\n"); return false;
    }
    uint32_t e_entry = 0u, e_phoff = 0u;
    uint16_t e_phentsize = 0u, e_phnum = 0u;
    memcpy(&e_entry, buf + 24, 4);
    memcpy(&e_phoff, buf + 28, 4);
    memcpy(&e_phentsize, buf + 42, 2);
    memcpy(&e_phnum, buf + 44, 2);

    memset(s->mem, 0, sizeof(s->mem));
    for (uint16_t i = 0u; i < e_phnum; ++i) {
        uint32_t off = e_phoff + (uint32_t)i * (uint32_t)e_phentsize;
        uint32_t p_type = 0u, p_offset = 0u, p_vaddr = 0u, p_filesz = 0u, p_memsz = 0u;
        memcpy(&p_type,   buf + off + 0,  4);
        memcpy(&p_offset, buf + off + 4,  4);
        memcpy(&p_vaddr,  buf + off + 8,  4);
        memcpy(&p_filesz, buf + off + 16, 4);
        memcpy(&p_memsz,  buf + off + 20, 4);
        if (p_type != 1u || p_memsz == 0u) continue;
        if (p_vaddr + p_memsz > 65536u) {
            free(buf);
            fprintf(stderr, "msp430_cycle_sim: segment 0x%x+0x%x out of 64KiB\n", p_vaddr, p_memsz);
            return false;
        }
        if (p_filesz > 0u) memcpy(s->mem + p_vaddr, buf + p_offset, p_filesz);
    }
    free(buf);
    *entry_out = (uint16_t)e_entry;
    return true;
}

static void msp_step(MspState *s) {
    uint16_t ins = fetch16(s);
    s->insns++;
    if (ins == 0x0000u) {
        s->halted = true;
        s->exit_code = 132;
        return;
    }

    uint16_t top = (ins >> 12u) & 0xFu;
    if (top == 1u) {
        int op = (ins >> 7u) & 7;
        int bw = (ins >> 6u) & 1;
        int as = (ins >> 4u) & 3;
        int r  = ins & 15;
        bool is_mem = false;
        uint16_t ea = 0u;
        uint16_t v = read_src(s, r, as, bw, &is_mem, &ea);
        s->cycles += fmt2_cycles(op, r, as);
        if (op == 0) { /* RRC */
            uint16_t old_c = (s->reg[2] & SR_C) ? 1u : 0u;
            uint16_t new_c = v & 1u;
            uint16_t res = (uint16_t)((v >> 1u) | (old_c << (bw ? 7u : 15u)));
            s->reg[2] &= (uint16_t)~(SR_C | SR_V);
            if (new_c) s->reg[2] |= SR_C;
            set_nz(s, res, bw);
            if (is_mem) wr_mem(s, ea, res, bw);
            else if (r != 3) s->reg[r] = bw ? (res & 0xFFu) : res;
        } else if (op == 1) { /* SWPB */
            uint16_t res = (uint16_t)(((v & 0xFFu) << 8u) | ((v >> 8u) & 0xFFu));
            if (is_mem) wr_mem(s, ea, res, 0);
            else if (r != 3) s->reg[r] = res;
        } else if (op == 2) { /* RRA */
            uint16_t new_c = v & 1u;
            uint16_t msb = v & (bw ? 0x80u : 0x8000u);
            uint16_t res = (uint16_t)((v >> 1u) | msb);
            s->reg[2] &= (uint16_t)~(SR_C | SR_V);
            if (new_c) s->reg[2] |= SR_C;
            set_nz(s, res, bw);
            if (is_mem) wr_mem(s, ea, res, bw);
            else if (r != 3) s->reg[r] = bw ? (res & 0xFFu) : res;
        } else if (op == 3) { /* SXT */
            uint16_t res = (uint16_t)(int16_t)(int8_t)(v & 0xFFu);
            s->reg[2] &= (uint16_t)~(SR_C | SR_V);
            set_nz(s, res, 0);
            if (res != 0u) s->reg[2] |= SR_C;
            if (is_mem) wr_mem(s, ea, res, 0);
            else if (r != 3) s->reg[r] = res;
        } else if (op == 4) { /* PUSH */
            s->reg[1] = (uint16_t)(s->reg[1] - 2u);
            wr_mem(s, s->reg[1], bw ? (v & 0xFFu) : v, 0);
        } else if (op == 5) { /* CALL */
            s->reg[1] = (uint16_t)(s->reg[1] - 2u);
            wr_mem(s, s->reg[1], s->reg[0], 0);
            s->reg[0] = v;
        } else if (op == 6) { /* RETI */
            s->reg[2] = rd16_raw(s, s->reg[1]); s->reg[1] = (uint16_t)(s->reg[1] + 2u);
            s->reg[0] = rd16_raw(s, s->reg[1]); s->reg[1] = (uint16_t)(s->reg[1] + 2u);
        } else {
            s->halted = true;
            s->exit_code = 132;
        }
    } else if (top == 2u || top == 3u) {
        int cond = (ins >> 10u) & 7;
        int16_t off = (int16_t)((int16_t)(ins << 6u) >> 6);
        int take = 0;
        int c = (s->reg[2] & SR_C) != 0u;
        int z = (s->reg[2] & SR_Z) != 0u;
        int n = (s->reg[2] & SR_N) != 0u;
        int v = (s->reg[2] & SR_V) != 0u;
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
        s->cycles += 2u; /* Format III jumps are always 2 cycles */
        if (take) s->reg[0] = (uint16_t)(s->reg[0] + (uint16_t)(off * 2));
    } else if (top >= 4u) {
        int sr = (ins >> 8u) & 15;
        int ad = (ins >> 7u) & 1;
        int bw = (ins >> 6u) & 1;
        int as = (ins >> 4u) & 3;
        int dr = ins & 15;
        bool src_mem = false;
        uint16_t src_ea = 0u;
        uint16_t src = read_src(s, sr, as, bw, &src_mem, &src_ea);
        uint16_t dst_ea = 0u;
        uint16_t dst = 0u;
        if (ad == 1) {
            uint16_t off = fetch16(s);
            dst_ea = (dr == 2) ? off : (uint16_t)(s->reg[dr] + off);
            if (top != 4u) dst = rd_mem(s, dst_ea, bw);
        } else {
            dst = bw ? (s->reg[dr] & 0xFFu) : s->reg[dr];
        }
        uint16_t res = 0u;
        bool write_dst = true;
        switch (top) {
            case 4u: res = src; break;
            case 5u: res = do_add(s, dst, src, 0u, bw); break;
            case 6u: res = do_add(s, dst, src, (s->reg[2] & SR_C) ? 1u : 0u, bw); break;
            case 7u: res = do_add(s, dst, (uint16_t)~src, (s->reg[2] & SR_C) ? 1u : 0u, bw); break;
            case 8u: res = do_add(s, dst, (uint16_t)~src, 1u, bw); break;
            case 9u: (void)do_add(s, dst, (uint16_t)~src, 1u, bw); write_dst = false; break;
            case 10u: { /* DADD (BCD add) */
                uint16_t cin = (s->reg[2] & SR_C) ? 1u : 0u;
                int digits = bw ? 2 : 4;
                uint16_t acc = 0u;
                for (int d = 0; d < digits; ++d) {
                    uint16_t da = (dst >> (d * 4)) & 0xFu;
                    uint16_t db = (src >> (d * 4)) & 0xFu;
                    uint16_t sum = (uint16_t)(da + db + cin);
                    if (sum >= 10u) { sum = (uint16_t)(sum - 10u); cin = 1u; }
                    else { cin = 0u; }
                    acc |= (uint16_t)((sum & 0xFu) << (d * 4));
                }
                res = acc;
                s->reg[2] &= (uint16_t)~SR_C;
                if (cin) s->reg[2] |= SR_C;
                set_nz(s, res, bw);
                break;
            }
            case 11u: { /* BIT */
                uint16_t r = (uint16_t)(dst & src);
                s->reg[2] &= (uint16_t)~(SR_C | SR_V);
                set_nz(s, r, bw);
                if (r != 0u) s->reg[2] |= SR_C;
                write_dst = false;
                break;
            }
            case 12u: res = (uint16_t)(dst & ~src); break;
            case 13u: res = (uint16_t)(dst | src);  break;
            case 14u: { /* XOR */
                uint16_t sign = bw ? 0x80u : 0x8000u;
                res = (uint16_t)(dst ^ src);
                s->reg[2] &= (uint16_t)~(SR_C | SR_V);
                set_nz(s, res, bw);
                if ((res & (bw ? 0xFFu : 0xFFFFu)) != 0u) s->reg[2] |= SR_C;
                if ((dst & sign) && (src & sign)) s->reg[2] |= SR_V;
                break;
            }
            case 15u: { /* AND */
                res = (uint16_t)(dst & src);
                s->reg[2] &= (uint16_t)~(SR_C | SR_V);
                set_nz(s, res, bw);
                if ((res & (bw ? 0xFFu : 0xFFFFu)) != 0u) s->reg[2] |= SR_C;
                break;
            }
            default:
                s->halted = true;
                s->exit_code = 132;
                return;
        }
        s->cycles += fmt1_cycles(sr, as, ad, write_dst && ad == 0 && dr == 0);
        if (write_dst) {
            if (ad == 1) wr_mem(s, dst_ea, res, bw);
            else if (dr != 3) s->reg[dr] = bw ? (res & 0xFFu) : res;
        }
    } else {
        s->halted = true;
        s->exit_code = 132;
    }
}

int main(int argc, char **argv) {
    bool show_cycles = false;
    uint64_t max_steps = MSP_DEFAULT_MAX_STEPS;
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
            fprintf(stderr, "Usage: msp430_cycle_sim [--cycles] [--max-steps N] <binary.elf>\n");
            return 2;
        }
    }
    if (!elf_path) {
        fprintf(stderr, "Usage: msp430_cycle_sim [--cycles] [--max-steps N] <binary.elf>\n");
        return 2;
    }

    static MspState st;
    memset(&st, 0, sizeof(st));
    uint16_t entry = 0u;
    if (!load_elf(&st, elf_path, &entry)) return 2;

    st.reg[0] = entry;
    st.reg[1] = 0xFE00u;

    while (!st.halted) {
        if (max_steps > 0u && st.insns >= max_steps) {
            fprintf(stderr, "msp430_cycle_sim: step limit exceeded (PC=0x%04x)\n", st.reg[0]);
            st.exit_code = 124;
            break;
        }
        msp_step(&st);
        /* Track stack usage once startup initializes SP (runtime/pir_rt_msp430.S sets SP) */
        if (st.reg[1] >= 0x0200u && st.reg[1] <= 0xFF00u) {
            if (!st.sp_valid) {
                st.sp_valid = true;
                st.sp_init  = st.reg[1];
                st.sp_min   = st.reg[1];
            } else if (st.reg[1] > st.sp_init) {
                /* Startup raised SP to __stack_top */
                st.sp_init = st.reg[1];
                st.sp_min  = st.reg[1];
            } else if (st.reg[1] < st.sp_min) {
                st.sp_min = st.reg[1];
            }
        }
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
