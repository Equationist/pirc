/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared Binary Format Definitions & Byte-Buffer / File I/O Primitives
 * Used by both direct object emitters (src/obj/) and the PIR linker (src/ld/).
 * Strictly standalone C99 with zero dependency on IR or compiler backends.
 */

#ifndef PIR_OBJ_FMT_H
#define PIR_OBJ_FMT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * Byte Buffer & Endian-Aware Memory / File I/O Helpers
 * ========================================================================= */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} PirByteBuf;

void     pir_bb_reserve(PirByteBuf *b, size_t extra);
void     pir_bb_append(PirByteBuf *b, const void *src, size_t n);
void     pir_bb_zeros(PirByteBuf *b, size_t n);
void     pir_bb_u8(PirByteBuf *b, uint8_t v);
void     pir_bb_u16(PirByteBuf *b, uint16_t v, bool be);
void     pir_bb_u32(PirByteBuf *b, uint32_t v, bool be);
void     pir_bb_u64(PirByteBuf *b, uint64_t v, bool be);
void     pir_bb_u16_le(PirByteBuf *b, uint16_t v);
void     pir_bb_u32_le(PirByteBuf *b, uint32_t v);
void     pir_bb_u64_le(PirByteBuf *b, uint64_t v);
void     pir_bb_u32_be(PirByteBuf *b, uint32_t v);
void     pir_bb_u64_be(PirByteBuf *b, uint64_t v);
void     pir_bb_align(PirByteBuf *b, size_t al);
void     pir_bb_fixed8(PirByteBuf *b, const char *s);
void     pir_bb_fixed16(PirByteBuf *b, const char *s);
void     pir_bb_uleb128(PirByteBuf *b, uint64_t v);
uint32_t pir_bb_strtab_add(PirByteBuf *st, const char *s);

uint16_t pir_buf_read_u16(const uint8_t *src, bool be);
uint32_t pir_buf_read_u32(const uint8_t *src, bool be);
uint64_t pir_buf_read_u64(const uint8_t *src, bool be);
void     pir_buf_patch_u16(uint8_t *dst, uint16_t v, bool be);
void     pir_buf_patch_u32(uint8_t *dst, uint32_t v, bool be);
void     pir_buf_patch_u64(uint8_t *dst, uint64_t v, bool be);

uint64_t pir_align_up_u64(uint64_t v, uint64_t align);
uint32_t pir_log2_align_u32(uint32_t align);
bool     pir_range_ok(size_t total, uint64_t off, uint64_t sz);
bool     pir_mul_u64_ok(uint64_t a, uint64_t b, uint64_t *out);
char    *pir_strtab_dup(const uint8_t *tab, size_t tab_len, size_t off);
uint32_t pir_fnv1a32_str(const char *s);
uint64_t pir_fnv1a64_bytes(uint64_t h, const void *data, size_t n);

uint8_t *pir_obj_read_file(const char *path, size_t *out_len);
bool     pir_obj_write_file(const char *path, const uint8_t *data, size_t len);
bool     pir_obj_write_exec_file(const char *path, const uint8_t *data, size_t len);

/* Shared ARM64 / x86-64 instruction patching & indirect stub helpers */
uint32_t pir_a64_encode_adrp(uint32_t base_insn, int64_t page_delta);
void     pir_a64_patch_lo12(uint8_t *loc, uint64_t val, unsigned shift);
void     pir_a64_patch_branch26(uint8_t *loc, int64_t byte_delta);
void     pir_emit_ind_stub_a64(uint8_t out[12], uint64_t stub_va, uint64_t slot_va);
void     pir_emit_ind_stub_x64(uint8_t out[6], uint64_t stub_va, uint64_t slot_va);

/* =========================================================================
 * ELF32 / ELF64 Constants & Header Writers
 * ========================================================================= */

#define ELF_ET_REL            1u
#define ELF_ET_EXEC           2u

#define ELF_CLASS_32          1u
#define ELF_CLASS_64          2u
#define ELF_DATA_LSB          1u
#define ELF_DATA_MSB          2u

/* Standard ELF e_machine values */
#define ELF_EM_SPARC          2u
#define ELF_EM_386            3u
#define ELF_EM_68K            4u
#define ELF_EM_MIPS           8u
#define ELF_EM_PPC            20u
#define ELF_EM_PPC64          21u
#define ELF_EM_S390           22u
#define ELF_EM_ARM            40u
#define ELF_EM_SPARCV9        43u
#define ELF_EM_X86_64         62u
#define ELF_EM_AVR            83u
#define ELF_EM_XTENSA         94u
#define ELF_EM_MSP430         105u
#define ELF_EM_DSPIC          118u
#define ELF_EM_8051           165u
#define ELF_EM_AARCH64        183u
#define ELF_EM_STM8           186u
#define ELF_EM_MCHP_PIC       204u
#define ELF_EM_Z80            220u
#define ELF_EM_RISCV          243u
#define ELF_EM_LOONGARCH      258u
#define ELF_EM_MOS            6502u

/* RISC-V ELF e_flags */
#define EF_RISCV_RVC              0x0001u
#define EF_RISCV_FLOAT_ABI_SINGLE 0x0002u
#define EF_RISCV_FLOAT_ABI_DOUBLE 0x0004u
#define EF_RISCV_RVE              0x0008u

/* Intel 8086 Real Mode e_flags (carried on EM_386) */
#define EF_I8086_REAL             0x0001u

/* i386 / i8086 16-bit ELF relocations */
#define R_386_16                  20u
#define R_386_PC16                21u
#define R_386_8                   22u
#define R_386_PC8                 23u

/* Microchip PIC24 / dsPIC (EM_DSPIC = 118) ELF relocations */
#define R_DSPIC_NONE              0u
#define R_DSPIC_32                1u
#define R_DSPIC_16                2u
#define R_DSPIC_16_PM             3u
#define R_DSPIC_MOV_IMM16         4u
#define R_DSPIC_MOV_IMM16_PM      5u
#define R_DSPIC_CALL23            6u
#define R_DSPIC_PCREL16           7u
#define R_DSPIC_FILE13            8u

/* ELF Section Header types */
#define ELF_SHT_NULL          0u
#define ELF_SHT_PROGBITS      1u
#define ELF_SHT_SYMTAB        2u
#define ELF_SHT_STRTAB        3u
#define ELF_SHT_RELA          4u
#define ELF_SHT_NOBITS        8u
#define ELF_SHT_REL           9u
#define ELF_SHT_INIT_ARRAY    14u
#define ELF_SHT_FINI_ARRAY    15u
#define ELF_SHT_PREINIT_ARRAY 16u
#define ELF_SHT_SYMTAB_SHNDX  18u

/* ELF Special Section Indices */
#define ELF_SHN_UNDEF         0u
#define ELF_SHN_LORESERVE     0xFF00u
#define ELF_SHN_ABS           0xFFF1u
#define ELF_SHN_COMMON        0xFFF2u
#define ELF_SHN_XINDEX        0xFFFFu

/* ELF Section Header flags */
#define ELF_SHF_WRITE         1u
#define ELF_SHF_ALLOC         2u
#define ELF_SHF_EXECINSTR     4u
#define ELF_SHF_INFO_LINK     0x40u
#define ELF_SHF_TLS           0x400u

/* ELF Program Header types & flags */
#define ELF_PT_NULL           0u
#define ELF_PT_LOAD           1u
#define ELF_PT_NOTE           4u
#define ELF_PT_PHDR           6u
#define ELF_PT_TLS            7u
#define ELF_PT_GNU_STACK      0x6474E551u

#define ELF_PF_X              1u
#define ELF_PF_W              2u
#define ELF_PF_R              4u

/* ELF Symbol binding, type, visibility */
#define ELF_STB_LOCAL         0u
#define ELF_STB_GLOBAL        1u
#define ELF_STB_WEAK          2u

#define ELF_STT_NOTYPE        0u
#define ELF_STT_OBJECT        1u
#define ELF_STT_FUNC          2u
#define ELF_STT_SECTION       3u
#define ELF_STT_TLS           6u

#define ELF_STV_DEFAULT       0u
#define ELF_STV_HIDDEN        2u

/* AArch64 ELF relocations */
#define R_AARCH64_NONE                        0u
#define R_AARCH64_ABS64                       257u
#define R_AARCH64_ABS32                       258u
#define R_AARCH64_ABS16                       259u
#define R_AARCH64_PREL64                      260u
#define R_AARCH64_PREL32                      261u
#define R_AARCH64_PREL16                      262u
#define R_AARCH64_ADR_PREL_LO21               274u
#define R_AARCH64_ADR_PREL_PG_HI21            275u
#define R_AARCH64_ADR_PREL_PG_HI21_NC         276u
#define R_AARCH64_ADD_ABS_LO12_NC             277u
#define R_AARCH64_LDST8_ABS_LO12_NC           278u
#define R_AARCH64_CONDBR19                    280u
#define R_AARCH64_JUMP26                      282u
#define R_AARCH64_CALL26                      283u
#define R_AARCH64_LDST16_ABS_LO12_NC          284u
#define R_AARCH64_LDST32_ABS_LO12_NC          285u
#define R_AARCH64_LDST64_ABS_LO12_NC          286u
#define R_AARCH64_LDST128_ABS_LO12_NC         299u
#define R_AARCH64_ADR_GOT_PAGE                311u
#define R_AARCH64_LD64_GOT_LO12_NC            312u
#define R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21   541u
#define R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC 542u
#define R_AARCH64_TLSLE_ADD_TPREL_HI12        549u
#define R_AARCH64_TLSLE_ADD_TPREL_LO12        550u
#define R_AARCH64_TLSLE_ADD_TPREL_LO12_NC     551u

/* x86-64 ELF relocations */
#define R_X86_64_NONE           0u
#define R_X86_64_64             1u
#define R_X86_64_PC32           2u
#define R_X86_64_PLT32          4u
#define R_X86_64_GOTPCREL       9u
#define R_X86_64_32             10u
#define R_X86_64_32S            11u
#define R_X86_64_16             12u
#define R_X86_64_PC16           13u
#define R_X86_64_8              14u
#define R_X86_64_PC8            15u
#define R_X86_64_GOTTPOFF       22u
#define R_X86_64_TPOFF32        23u
#define R_X86_64_PC64           24u
#define R_X86_64_GOTPCRELX      41u
#define R_X86_64_REX_GOTPCRELX  42u

/* Shared ELF header emitters (used by both obj_elf.c and ld_elf.c) */
void pir_elf_emit_ehdr(PirByteBuf *out, bool is_64, bool be, uint8_t osabi,
                       uint16_t e_type, uint16_t e_machine, uint64_t e_entry,
                       uint64_t e_phoff, uint64_t e_shoff, uint32_t e_flags,
                       uint16_t e_phnum, uint16_t e_shnum, uint16_t e_shstrndx);

void pir_elf_emit_phdr(PirByteBuf *out, bool is_64, bool be,
                       uint32_t p_type, uint32_t p_flags, uint64_t p_offset,
                       uint64_t p_vaddr, uint64_t p_paddr,
                       uint64_t p_filesz, uint64_t p_memsz, uint64_t p_align);

void pir_elf_emit_shdr(PirByteBuf *out, bool is_64, bool be,
                       uint32_t sh_name, uint32_t sh_type,
                       uint64_t sh_flags, uint64_t sh_addr, uint64_t sh_offset,
                       uint64_t sh_size, uint32_t sh_link, uint32_t sh_info,
                       uint64_t sh_addralign, uint64_t sh_entsize);

/* =========================================================================
 * Mach-O 64-bit Constants (macOS ARM64 & x86-64)
 * ========================================================================= */

#define MACHO_MAGIC_64                 0xFEEDFACFu
#define MACHO_CPU_TYPE_X86_64          0x01000007u
#define MACHO_CPU_TYPE_ARM64           0x0100000Cu
#define MACHO_CPU_SUBTYPE_X86_64_ALL   3u
#define MACHO_CPU_SUBTYPE_ARM64_ALL    0u

#define MACHO_MH_OBJECT                1u
#define MACHO_MH_EXECUTE               2u
#define MACHO_MH_DYLIB                 6u

#define MACHO_MH_NOUNDEFS              0x00000001u
#define MACHO_MH_DYLDLINK              0x00000004u
#define MACHO_MH_TWOLEVEL              0x00000080u
#define MACHO_MH_SUBSECTIONS_VIA_SYM   0x00002000u
#define MACHO_MH_PIE                   0x00200000u
#define MACHO_MH_HAS_TLV_DESCRIPTORS   0x00800000u

#define MACHO_LC_REQ_DYLD              0x80000000u
#define MACHO_LC_SYMTAB                0x02u
#define MACHO_LC_DYSYMTAB              0x0Bu
#define MACHO_LC_LOAD_DYLIB            0x0Cu
#define MACHO_LC_ID_DYLIB              0x0Du
#define MACHO_LC_LOAD_DYLINKER         0x0Eu
#define MACHO_LC_SEGMENT_64            0x19u
#define MACHO_LC_UUID                  0x1Bu
#define MACHO_LC_CODE_SIGNATURE        0x1Du
#define MACHO_LC_DYLD_INFO_ONLY        (0x22u | MACHO_LC_REQ_DYLD)
#define MACHO_LC_MAIN                  (0x28u | MACHO_LC_REQ_DYLD)
#define MACHO_LC_SOURCE_VERSION        0x2Au
#define MACHO_LC_BUILD_VERSION         0x32u
#define MACHO_LC_DYLD_EXPORTS_TRIE     (0x33u | MACHO_LC_REQ_DYLD)
#define MACHO_LC_DYLD_CHAINED_FIXUPS   (0x34u | MACHO_LC_REQ_DYLD)

#define MACHO_PLATFORM_MACOS           1u

#define MACHO_S_REGULAR                0x00u
#define MACHO_S_ZEROFILL               0x01u
#define MACHO_S_CSTRING_LITERALS       0x02u
#define MACHO_S_4BYTE_LITERALS         0x03u
#define MACHO_S_8BYTE_LITERALS         0x04u
#define MACHO_S_NON_LAZY_SYMBOL_PTRS   0x06u
#define MACHO_S_SYMBOL_STUBS           0x08u
#define MACHO_S_MOD_INIT_FUNC_PTRS     0x09u
#define MACHO_S_MOD_TERM_FUNC_PTRS     0x0Au
#define MACHO_S_COALESCED              0x0Bu
#define MACHO_S_16BYTE_LITERALS        0x0Eu
#define MACHO_S_THREAD_LOCAL_REGULAR   0x11u
#define MACHO_S_THREAD_LOCAL_ZEROFILL  0x12u
#define MACHO_S_THREAD_LOCAL_VARIABLES 0x13u
#define MACHO_S_THREAD_LOCAL_VAR_PTRS  0x14u
#define MACHO_S_ATTR_PURE_INSTS        0x80000000u
#define MACHO_S_ATTR_STRIP_STATIC_SYMS 0x20000000u
#define MACHO_S_ATTR_NO_DEAD_STRIP     0x10000000u
#define MACHO_S_ATTR_LIVE_SUPPORT      0x08000000u
#define MACHO_S_ATTR_DEBUG             0x02000000u
#define MACHO_S_ATTR_SOME_INSTS        0x00000400u

#define MACHO_N_STAB                   0xE0u
#define MACHO_N_PEXT                   0x10u
#define MACHO_N_TYPE                   0x0Eu
#define MACHO_N_EXT                    0x01u
#define MACHO_N_UNDF                   0x00u
#define MACHO_N_ABS                    0x02u
#define MACHO_N_SECT                   0x0Eu
#define MACHO_N_WEAK_REF               0x0040u
#define MACHO_N_WEAK_DEF               0x0080u

/* ARM64 Mach-O relocation types */
#define ARM64_RELOC_UNSIGNED            0u
#define ARM64_RELOC_SUBTRACTOR          1u
#define ARM64_RELOC_BRANCH26            2u
#define ARM64_RELOC_PAGE21              3u
#define ARM64_RELOC_PAGEOFF12           4u
#define ARM64_RELOC_GOT_LOAD_PAGE21     5u
#define ARM64_RELOC_GOT_LOAD_PAGEOFF12  6u
#define ARM64_RELOC_POINTER_TO_GOT      7u
#define ARM64_RELOC_TLVP_LOAD_PAGE21    8u
#define ARM64_RELOC_TLVP_LOAD_PAGEOFF12 9u
#define ARM64_RELOC_ADDEND              10u

/* x86-64 Mach-O relocation types */
#define X86_64_RELOC_UNSIGNED    0u
#define X86_64_RELOC_SIGNED      1u
#define X86_64_RELOC_BRANCH      2u
#define X86_64_RELOC_GOT_LOAD    3u
#define X86_64_RELOC_GOT         4u
#define X86_64_RELOC_SUBTRACTOR  5u
#define X86_64_RELOC_SIGNED_1    6u
#define X86_64_RELOC_SIGNED_2    7u
#define X86_64_RELOC_SIGNED_4    8u
#define X86_64_RELOC_TLV         9u

/* =========================================================================
 * PE32+ / COFF Constants (Windows x86-64 & ARM64)
 * ========================================================================= */

#define COFF_MACHINE_AMD64              0x8664u
#define COFF_MACHINE_ARM64              0xAA64u
#define COFF_MAX_SECTIONS               0xFEFFu

#define COFF_SCN_CNT_CODE               0x00000020u
#define COFF_SCN_CNT_INITIALIZED_DATA   0x00000040u
#define COFF_SCN_CNT_UNINITIALIZED_DATA 0x00000080u
#define COFF_SCN_LNK_INFO               0x00000200u
#define COFF_SCN_LNK_REMOVE             0x00000800u
#define COFF_SCN_LNK_COMDAT             0x00001000u
#define COFF_SCN_LNK_NRELOC_OVFL        0x01000000u
#define COFF_SCN_MEM_DISCARDABLE        0x02000000u
#define COFF_SCN_MEM_EXECUTE            0x20000000u
#define COFF_SCN_MEM_READ               0x40000000u
#define COFF_SCN_MEM_WRITE              0x80000000u

#define COFF_SYM_CLASS_EXTERNAL         2u
#define COFF_SYM_CLASS_STATIC           3u
#define COFF_SYM_CLASS_LABEL            6u
#define COFF_SYM_CLASS_WEAK_EXTERNAL    105u
#define COFF_SYM_ABSOLUTE               0xFFFFu
#define COFF_WEAK_EXTERN_SEARCH_ALIAS   3u

/* AMD64 COFF relocation types */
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

/* ARM64 COFF relocation types */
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
#define IMAGE_REL_ARM64_BRANCH19       0x000Fu
#define IMAGE_REL_ARM64_REL32          0x0011u

/* PE32+ executable header constants */
#define PE_MAGIC_PE32PLUS                0x020Bu
#define PE_FILE_EXECUTABLE_IMAGE         0x0002u
#define PE_FILE_LARGE_ADDRESS_AWARE      0x0020u
#define PE_SUBSYSTEM_WINDOWS_GUI             2u
#define PE_SUBSYSTEM_WINDOWS_CUI             3u
#define PE_SUBSYSTEM_EFI_APPLICATION         10u
#define PE_SUBSYSTEM_EFI_BOOT_SERVICE_DRIVER 11u
#define PE_SUBSYSTEM_EFI_RUNTIME_DRIVER      12u
#define PE_SUBSYSTEM_EFI_ROM                 13u
#define PE_DLLCHAR_HIGH_ENTROPY_VA       0x0020u
#define PE_DLLCHAR_DYNAMIC_BASE          0x0040u
#define PE_DLLCHAR_NX_COMPAT             0x0100u
#define PE_DLLCHAR_TERMINAL_SERVER_AWARE 0x8000u
#define PE_DIR_IMPORT                    1u
#define PE_DIR_BASERELOC                 5u
#define PE_DIR_TLS                       9u
#define PE_DIR_IAT                       12u
#define PE_REL_BASED_DIR64               10u

#endif /* PIR_OBJ_FMT_H */
