#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Regression test suite for the 6 verified pirld bug fixes:
#   1. PE $-grouped section sorting interleaving unrelated prefixes
#   2. PE IMAGE_TLS_DIRECTORY64.AddressOfIndex ignoring user-defined _tls_index
#   3. Misaligned COMMON symbols in -T linker scripts
#   4. Orphan .tdata / .tbss sections under -T linker scripts
#   5. Mach-O chained fixup rejecting non-4-byte-aligned 64-bit pointers
#   6. ARM32 R_ARM_CALL BL->BLX mask must not convert unconditional B to BLX

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PIRC="${1:-$ROOT/build/pirc}"
PIRLD="${2:-$ROOT/build/pirld}"
export PIRC PIRLD

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/audit_ld_reg.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

echo "=== Audit Linker Regression Tests (pirld=$PIRLD) ==="

python3 - "$PIRLD" "$TMP_DIR" << 'PYEOF'
import os
import struct
import subprocess
import sys

PIRLD = sys.argv[1]
TMP = sys.argv[2]

PASS = 0
FAIL = 0

def ok(name):
    global PASS
    PASS += 1
    print(f"  PASS: {name}")

def fail(name, msg):
    global FAIL
    FAIL += 1
    print(f"  FAIL: {name}: {msg}")

def run_ld(args, expect_ok=True):
    r = subprocess.run([PIRLD] + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if expect_ok and r.returncode != 0:
        raise RuntimeError(f"pirld failed (rc={r.returncode}): {r.stderr}")
    return r

# =========================================================================
# Minimal COFF x86-64 object builder
# =========================================================================
def build_coff_x64(sections, symbols):
    """
    sections: list of (name, data_bytes, characteristics, relocs)
      relocs: list of (vaddr, sym_idx, rtype)
    symbols: list of (name, value, sec_num_1based, stype, sclass)
    """
    strtab = bytearray(4) # first 4 bytes = total size
    def add_str(s):
        off = len(strtab)
        strtab.extend(s.encode("ascii") + b"\x00")
        return off

    def encode_name8(s):
        b = s.encode("ascii")
        if len(b) <= 8:
            return b.ljust(8, b"\x00")
        off = add_str(s)
        return f"/{off}".encode("ascii").ljust(8, b"\x00")

    def encode_symname(s):
        b = s.encode("ascii")
        if len(b) <= 8:
            return b.ljust(8, b"\x00")
        off = add_str(s)
        return struct.pack("<II", 0, off)

    nsec = len(sections)
    hdr_size = 20 + nsec * 40
    cur_off = hdr_size
    sec_hdrs = bytearray()
    sec_blobs = bytearray()

    for name, data, chars, relocs in sections:
        raw_off = cur_off if len(data) > 0 else 0
        raw_sz = len(data)
        sec_blobs.extend(data)
        cur_off += raw_sz
        rel_off = cur_off if len(relocs) > 0 else 0
        for rv, rsym, rty in relocs:
            sec_blobs.extend(struct.pack("<IIH", rv, rsym, rty))
        cur_off += len(relocs) * 10
        sec_hdrs.extend(struct.pack(
            "<8sIIIIIIHHI",
            encode_name8(name), 0, 0, raw_sz, raw_off, rel_off, 0,
            len(relocs), 0, chars
        ))

    sym_off = cur_off
    sym_blob = bytearray()
    for name, val, sec_num, stype, sclass in symbols:
        sym_blob.extend(encode_symname(name))
        sym_blob.extend(struct.pack("<IhHBB", val, sec_num, stype, sclass, 0))

    struct.pack_into("<I", strtab, 0, len(strtab))
    coff_hdr = struct.pack("<HHIIIHH", 0x8664, nsec, 0, sym_off, len(symbols), 0, 0)
    return bytes(coff_hdr + sec_hdrs + sec_blobs + sym_blob + strtab)

def parse_pe_sections(pe):
    pe_off = struct.unpack_from("<I", pe, 0x3C)[0]
    assert pe[pe_off:pe_off+4] == b"PE\x00\x00"
    nsec = struct.unpack_from("<H", pe, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", pe, pe_off + 20)[0]
    opt_off = pe_off + 24
    image_base = struct.unpack_from("<Q", pe, opt_off + 24)[0]
    # Data directories start at opt_off + 112 for PE32+
    dirs = []
    for i in range(16):
        rva, sz = struct.unpack_from("<II", pe, opt_off + 112 + i * 8)
        dirs.append((rva, sz))
    sec_off = opt_off + opt_sz
    secs = {}
    for i in range(nsec):
        off = sec_off + i * 40
        raw_name = pe[off:off+8].rstrip(b"\x00").decode("ascii", errors="replace")
        vsize, rva, raw_sz, raw_ptr = struct.unpack_from("<IIII", pe, off + 8)
        secs[raw_name] = (rva, vsize, raw_ptr, raw_sz, pe[raw_ptr:raw_ptr+raw_sz])
    return image_base, dirs, secs

# -------------------------------------------------------------------------
# Test 1: PE $-grouped section sorting must keep prefixes contiguous
# -------------------------------------------------------------------------
try:
    SCN_CODE  = 0x60000020
    SCN_RDATA = 0x40000040
    p_xca = struct.pack("<Q", 0x1111111111111111)
    p_xcu = struct.pack("<Q", 0x2222222222222222)
    p_xcz = struct.pack("<Q", 0x3333333333333333)
    p_bad = struct.pack("<Q", 0xDEADBEEFCAFEBABE)
    obj_bytes = build_coff_x64(
        [
            (".text",      b"\x31\xC0\xC3", SCN_CODE,  []),
            (".CRT$XCZ",   p_xcz,           SCN_RDATA, []),
            (".rdata$XCB", p_bad,           SCN_RDATA, []),
            (".CRT$XCA",   p_xca,           SCN_RDATA, []),
            (".CRT$XCU",   p_xcu,           SCN_RDATA, []),
        ],
        [
            ("main", 0, 1, 0x20, 2),
        ],
    )
    obj_path = os.path.join(TMP, "pe_dollar.obj")
    exe_path = os.path.join(TMP, "pe_dollar.exe")
    with open(obj_path, "wb") as f:
        f.write(obj_bytes)
    run_ld(["--entry", "main", "-o", exe_path, obj_path])
    pe = open(exe_path, "rb").read()
    _, _, secs = parse_pe_sections(pe)
    rdata_bytes = secs[".rdata"][4]
    expected_crt = p_xca + p_xcu + p_xcz
    if expected_crt in rdata_bytes and p_bad in rdata_bytes:
        ok("Bug 1: PE $-grouped .CRT$XCA/.CRT$XCU/.CRT$XCZ contiguous (not interleaved by .rdata$XCB)")
    else:
        fail("Bug 1", f".CRT$* not contiguous in .rdata: {rdata_bytes[:64].hex()}")
except Exception as e:
    fail("Bug 1", str(e))

# -------------------------------------------------------------------------
# Test 2: PE IMAGE_TLS_DIRECTORY64.AddressOfIndex uses user-defined _tls_index
# -------------------------------------------------------------------------
try:
    SCN_CODE = 0x60000020
    SCN_DATA = 0xC0000040
    data_blob = b"\xAA" * 16 + struct.pack("<I", 0x12345678)
    tls_blob  = struct.pack("<Q", 0xCAFEBABE00000001)
    obj_bytes = build_coff_x64(
        [
            (".text", b"\x31\xC0\xC3", SCN_CODE, []),
            (".data", data_blob,       SCN_DATA, []),
            (".tls",  tls_blob,        SCN_DATA, []),
        ],
        [
            ("main",       0,  1, 0x20, 2),
            ("_tls_index", 16, 2, 0x00, 2),
        ],
    )
    obj_path = os.path.join(TMP, "pe_tls.obj")
    exe_path = os.path.join(TMP, "pe_tls.exe")
    with open(obj_path, "wb") as f:
        f.write(obj_bytes)
    run_ld(["--entry", "main", "-o", exe_path, obj_path])
    pe = open(exe_path, "rb").read()
    img_base, dirs, secs = parse_pe_sections(pe)
    tls_dir_rva, tls_dir_sz = dirs[9]
    assert tls_dir_rva != 0 and tls_dir_sz >= 40, "missing TLS directory"
    # Locate tls_dir_rva inside .rdata
    rd_rva, _, rd_ptr, _, _ = secs[".rdata"]
    td_foff = rd_ptr + (tls_dir_rva - rd_rva)
    addr_of_index = struct.unpack_from("<Q", pe, td_foff + 16)[0]
    d_rva, _, d_ptr, _, _ = secs[".data"]
    expected_va = img_base + d_rva + 16
    if addr_of_index == expected_va:
        val_at_idx = struct.unpack_from("<I", pe, d_ptr + 16)[0]
        if val_at_idx == 0x12345678:
            ok("Bug 2: PE IMAGE_TLS_DIRECTORY64.AddressOfIndex points to user-defined _tls_index")
        else:
            fail("Bug 2", f"value at _tls_index mismatch: {val_at_idx:#x}")
    else:
        fail("Bug 2", f"AddressOfIndex={addr_of_index:#x}, expected user _tls_index={expected_va:#x}")
except Exception as e:
    fail("Bug 2", str(e))

# =========================================================================
# Minimal ELF64 x86-64 object builder
# =========================================================================
def build_elf64_x64(sections, symbols, relas_by_sec=None):
    """
    sections: list of (name, sh_type, sh_flags, align, data_bytes) (excluding SHT_NULL)
    symbols: list of (name, bind, stype, shndx, value, size) (excluding STN_UNDEF)
    relas_by_sec: dict sec_idx_1based -> list of (offset, sym_idx_1based, rtype, addend)
    """
    relas_by_sec = relas_by_sec or {}
    shstr = bytearray(b"\x00")
    strtab = bytearray(b"\x00")
    def add_s(buf, s):
        off = len(buf)
        buf.extend(s.encode("ascii") + b"\x00")
        return off

    # Assemble symtab
    sym_bytes = bytearray(24) # STN_UNDEF
    first_global = 1
    for i, (sname, bind, stype, shndx, val, sz) in enumerate(symbols):
        noff = add_s(strtab, sname) if sname else 0
        info = (bind << 4) | (stype & 0xF)
        sym_bytes.extend(struct.pack("<IBBHQQ", noff, info, 0, shndx, val, sz))
        if bind == 0:
            first_global = i + 2

    # Section layout: [0]=NULL, [1..N]=user secs, then rela secs, then .symtab, .strtab, .shstrtab
    sh_entries = []
    blob = bytearray(64) # reserve Ehdr

    def emit_blob(data, al=1):
        if al > 1 and len(blob) % al:
            blob.extend(b"\x00" * (al - len(blob) % al))
        off = len(blob)
        blob.extend(data)
        return off

    # [0] NULL
    sh_entries.append((0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
    for name, stype, sflags, al, data in sections:
        noff = add_s(shstr, name)
        if stype == 8: # SHT_NOBITS
            off = len(blob)
            sz = data if isinstance(data, int) else len(data)
        else:
            off = emit_blob(data, al)
            sz = len(data)
        sh_entries.append((noff, stype, sflags, 0, off, sz, 0, 0, al, 0))

    # Reserve symtab/strtab/shstrtab indices
    n_rela = len(relas_by_sec)
    symtab_idx = 1 + len(sections) + n_rela
    strtab_idx = symtab_idx + 1
    shstr_idx  = symtab_idx + 2

    for target_shndx, rlist in relas_by_sec.items():
        rname = ".rela" + sections[target_shndx - 1][0]
        noff = add_s(shstr, rname)
        rb = bytearray()
        for roff, rsym, rty, radd in rlist:
            rb.extend(struct.pack("<QQq", roff, (rsym << 32) | rty, radd))
        off = emit_blob(rb, 8)
        sh_entries.append((noff, 4, 0, 0, off, len(rb), symtab_idx, target_shndx, 8, 24))

    sym_off = emit_blob(sym_bytes, 8)
    sh_entries.append((add_s(shstr, ".symtab"), 2, 0, 0, sym_off, len(sym_bytes), strtab_idx, first_global, 8, 24))
    str_off = emit_blob(strtab, 1)
    sh_entries.append((add_s(shstr, ".strtab"), 3, 0, 0, str_off, len(strtab), 0, 0, 1, 0))
    shstr_name = add_s(shstr, ".shstrtab")
    shstr_off = emit_blob(shstr, 1)
    sh_entries.append((shstr_name, 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0))

    if len(blob) % 8:
        blob.extend(b"\x00" * (8 - len(blob) % 8))
    shoff = len(blob)
    for e in sh_entries:
        blob.extend(struct.pack("<IIQQQQIIQQ", *e))

    # Patch Ehdr
    e_ident = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
    ehdr = struct.pack("<16sHHIQQQIHHHHHH", e_ident, 1, 62, 1, 0, 0, shoff, 0, 64, 0, 0, 64, len(sh_entries), shstr_idx)
    blob[0:64] = ehdr
    return bytes(blob)

def parse_elf64_phdrs(elf):
    e_phoff = struct.unpack_from("<Q", elf, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", elf, 54)
    phdrs = []
    for i in range(e_phnum):
        p_type, p_flags, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", elf, e_phoff + i * e_phentsize
        )
        phdrs.append((p_type, p_flags, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_align))
    return phdrs

def read_elf64_vaddr_bytes(elf, va, n):
    for p_type, _, p_off, p_vaddr, _, p_filesz, _, _ in parse_elf64_phdrs(elf):
        if p_type == 1 and p_vaddr <= va and va + n <= p_vaddr + p_filesz:
            foff = p_off + (va - p_vaddr)
            return elf[foff:foff+n]
    raise RuntimeError(f"vaddr {va:#x} not mapped in PT_LOAD")

# -------------------------------------------------------------------------
# Test 3: Misaligned COMMON symbols in -T linker scripts
# -------------------------------------------------------------------------
try:
    obj_bytes = build_elf64_x64(
        [
            (".text", 1, 6, 4, b"\x90\xC3"),         # sec 1
            (".data", 1, 3, 1, b"\x00" * 9),          # sec 2: 1 byte + 8-byte ptr slot (odd size=9)
        ],
        [
            ("_start",   1, 2, 1,      0,  2),        # sym 1
            ("big_comm", 1, 1, 0xFFF2, 64, 128),      # sym 2: SHN_COMMON align=64 size=128
            ("ptr_slot", 1, 1, 2,      1,  8),        # sym 3
        ],
        relas_by_sec={
            2: [(1, 2, 1, 0)], # R_X86_64_64 at .data+1 -> big_comm
        },
    )
    obj_path = os.path.join(TMP, "comm_align.o")
    with open(obj_path, "wb") as f:
        f.write(obj_bytes)

    # Case 3a: implicit .bss VMA right after odd-sized .data
    ld_a = os.path.join(TMP, "comm_a.ld")
    out_a = os.path.join(TMP, "comm_a.elf")
    with open(ld_a, "w") as f:
        f.write("SECTIONS { . = 0x401000; .text : { *(.text) } .data : { *(.data) } .bss : { *(COMMON) } }\n")
    run_ld(["-T", ld_a, "-o", out_a, obj_path])
    elf_a = open(out_a, "rb").read()
    # .data is at 0x401002 (right after 2B .text); ptr_slot is at 0x401003
    addr_a = struct.unpack("<Q", read_elf64_vaddr_bytes(elf_a, 0x401003, 8))[0]

    # Case 3b: explicit unaligned .bss VMA 0x402003
    ld_b = os.path.join(TMP, "comm_b.ld")
    out_b = os.path.join(TMP, "comm_b.elf")
    with open(ld_b, "w") as f:
        f.write("SECTIONS { . = 0x401000; .text : { *(.text) } .data : { *(.data) } .bss 0x402003 : { *(COMMON) } }\n")
    run_ld(["-T", ld_b, "-o", out_b, obj_path])
    elf_b = open(out_b, "rb").read()
    addr_b = struct.unpack("<Q", read_elf64_vaddr_bytes(elf_b, 0x401003, 8))[0]

    if addr_a != 0 and (addr_a % 64) == 0 and addr_b != 0 and (addr_b % 64) == 0:
        ok(f"Bug 3: COMMON symbols aligned to 64 in -T scripts (addr_a={addr_a:#x}, addr_b={addr_b:#x})")
    else:
        fail("Bug 3", f"misaligned COMMON: addr_a={addr_a:#x} (mod64={addr_a%64}), addr_b={addr_b:#x} (mod64={addr_b%64})")
except Exception as e:
    fail("Bug 3", str(e))

# -------------------------------------------------------------------------
# Test 4: Orphan .tdata / .tbss sections under -T linker scripts
# -------------------------------------------------------------------------
try:
    SHF_TLS = 0x400
    obj_bytes = build_elf64_x64(
        [
            (".text",        1, 6,           4, b"\x90\xC3"),
            (".tbss",        8, 3 | SHF_TLS, 8, 16),
            (".tdata",       1, 3 | SHF_TLS, 8, struct.pack("<Q", 0x1122334455667788)),
            (".tdata.extra", 1, 3 | SHF_TLS, 8, struct.pack("<Q", 0x8877665544332211)),
        ],
        [
            ("_start", 1, 2, 1, 0, 2),
        ],
    )
    obj_path = os.path.join(TMP, "tls_orphan.o")
    with open(obj_path, "wb") as f:
        f.write(obj_bytes)

    # Case 4a: -T script with NO .tdata/.tbss rules -> place_unmatched_and_got creates dedicated TLS sections
    ld_4a = os.path.join(TMP, "tls_4a.ld")
    out_4a = os.path.join(TMP, "tls_4a.elf")
    with open(ld_4a, "w") as f:
        f.write("SECTIONS { . = 0x401000; .text : { *(.text) } .data : { *(.data) } .bss : { *(.bss) } }\n")
    run_ld(["-T", ld_4a, "-o", out_4a, obj_path])
    elf_4a = open(out_4a, "rb").read()
    tls_4a = [p for p in parse_elf64_phdrs(elf_4a) if p[0] == 7] # PT_TLS

    # Case 4b: -T script defining .tdata/.tbss, with .tdata.extra as orphan collected into .tdata
    ld_4b = os.path.join(TMP, "tls_4b.ld")
    out_4b = os.path.join(TMP, "tls_4b.elf")
    with open(ld_4b, "w") as f:
        f.write("SECTIONS { . = 0x401000; .text : { *(.text) } .tdata : { *(.tdata) } .tbss : { *(.tbss) } }\n")
    run_ld(["-T", ld_4b, "-o", out_4b, obj_path])
    elf_4b = open(out_4b, "rb").read()
    tls_4b = [p for p in parse_elf64_phdrs(elf_4b) if p[0] == 7]

    if (len(tls_4a) == 1 and tls_4a[0][5] == 16 and tls_4a[0][6] >= 32 and
        len(tls_4b) == 1 and tls_4b[0][5] == 16 and tls_4b[0][6] >= 32):
        ok(f"Bug 4: Orphan .tdata/.tbss emit valid PT_TLS under -T scripts (4a filesz={tls_4a[0][5]} memsz={tls_4a[0][6]}, 4b filesz={tls_4b[0][5]} memsz={tls_4b[0][6]})")
    else:
        fail("Bug 4", f"unexpected PT_TLS: 4a={tls_4a}, 4b={tls_4b}")
except Exception as e:
    fail("Bug 4", str(e))

# -------------------------------------------------------------------------
# Test 5: Mach-O chained fixup rejects non-4-byte-aligned 64-bit pointer
# -------------------------------------------------------------------------
def build_macho64_arm64(data_bytes, data_relocs):
    """
    data_relocs: list of (r_addr, sym_idx, r_pcrel, r_len, r_extern, r_type)
    """
    text_bytes = struct.pack("<I", 0xD65F03C0) # ret
    # Header (32) + LC_SEGMENT_64 (72 + 2*80 = 232) + LC_SYMTAB (24) = 288
    hdr_sz = 32
    seg_cmd_sz = 72 + 2 * 80
    sym_cmd_sz = 24
    sizeofcmds = seg_cmd_sz + sym_cmd_sz
    sec_data_off = hdr_sz + sizeofcmds
    text_off = sec_data_off
    data_off = text_off + len(text_bytes)
    # align data_off to 8
    pad1 = (8 - (data_off % 8)) % 8
    data_off += pad1
    reloff = data_off + len(data_bytes)
    pad2 = (8 - (reloff % 8)) % 8
    reloff += pad2
    rel_blob = bytearray()
    for r_addr, r_sym, r_pc, r_len, r_ext, r_ty in data_relocs:
        w1 = (r_sym & 0xFFFFFF) | (r_pc << 24) | (r_len << 25) | (r_ext << 27) | (r_ty << 28)
        rel_blob.extend(struct.pack("<II", r_addr, w1))
    symoff = reloff + len(rel_blob)
    strtab = b"\x00_main\x00"
    # 1 symbol: _main in sect 1
    sym_blob = struct.pack("<IBBHQ", 1, 0x0F, 1, 0, 0)
    stroff = symoff + len(sym_blob)

    mh = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 1, 2, sizeofcmds, 0, 0)
    seg = struct.pack("<II16sQQQQIIII",
        0x19, seg_cmd_sz, b"",
        0, (data_off - text_off) + len(data_bytes),
        text_off, (data_off - text_off) + len(data_bytes),
        7, 7, 2, 0
    )
    s_text = struct.pack("<16s16sQQIIIIIIII",
        b"__text", b"__TEXT", 0, len(text_bytes), text_off, 2, 0, 0, 0x80000400, 0, 0, 0
    )
    s_data = struct.pack("<16s16sQQIIIIIIII",
        b"__data", b"__DATA", data_off - text_off, len(data_bytes), data_off, 0,
        reloff, len(data_relocs), 0, 0, 0, 0
    )
    lc_sym = struct.pack("<IIIIII", 0x02, sym_cmd_sz, symoff, 1, stroff, len(strtab))
    return (mh + seg + s_text + s_data + lc_sym +
            text_bytes + b"\x00" * pad1 + data_bytes + b"\x00" * pad2 +
            bytes(rel_blob) + sym_blob + strtab)

try:
    bad_obj = build_macho64_arm64(
        b"\x00" + b"\x00" * 16, # 1 byte pad + two 8-byte pointers at offsets 1 and 9 (misaligned!)
        [
            (1, 0, 0, 3, 1, 0), # ARM64_RELOC_UNSIGNED len=8 extern sym 0 (_main) at offset 1
            (9, 0, 0, 3, 1, 0), # at offset 9
        ],
    )
    bad_path = os.path.join(TMP, "macho_unaligned.o")
    out_bad = os.path.join(TMP, "macho_unaligned.out")
    with open(bad_path, "wb") as f:
        f.write(bad_obj)
    res_bad = run_ld(["-o", out_bad, bad_path], expect_ok=False)

    good_obj = build_macho64_arm64(
        b"\x00" * 16, # two 8-byte pointers at offsets 0 and 8 (aligned!)
        [
            (0, 0, 0, 3, 1, 0),
            (8, 0, 0, 3, 1, 0),
        ],
    )
    good_path = os.path.join(TMP, "macho_aligned.o")
    out_good = os.path.join(TMP, "macho_aligned.out")
    with open(good_path, "wb") as f:
        f.write(good_obj)
    run_ld(["-o", out_good, good_path], expect_ok=True)

    if res_bad.returncode != 0 and "not 4-byte aligned" in res_bad.stderr:
        ok("Bug 5: Mach-O chained fixup rejects misaligned 64-bit pointer & accepts aligned pointers")
    else:
        fail("Bug 5", f"expected misaligned error, got rc={res_bad.returncode}, stderr={res_bad.stderr!r}")
except Exception as e:
    fail("Bug 5", str(e))

# -------------------------------------------------------------------------
# Test 6: ARM32 R_ARM_CALL BL->BLX mask must not convert B (0xEA) to BLX
# -------------------------------------------------------------------------
def build_elf32_arm():
    shstr = bytearray(b"\x00")
    strtab = bytearray(b"\x00")
    def add_s(buf, s):
        off = len(buf)
        buf.extend(s.encode("ascii") + b"\x00")
        return off

    # .text:
    #   +0: B  0  (0xEAFFFFFE) with R_ARM_CALL (28) -> thumb_fn
    #   +4: BL 0  (0xEBFFFFFE) with R_ARM_CALL (28) -> thumb_fn
    #   +8: NOP   (0xE1A00000)
    #   +12: NOP  (0xE1A00000)
    #   +16: thumb_fn (Thumb bx lr = 0x4770, nop = 0x46C0)
    text = struct.pack("<IIIIHH", 0xEAFFFFFE, 0xEBFFFFFE, 0xE1A00000, 0xE1A00000, 0x4770, 0x46C0)

    # SHT_REL entries (offset, info=(sym<<8)|type)
    rel_text = struct.pack("<IIII",
        0, (2 << 8) | 28, # R_ARM_CALL on B
        4, (2 << 8) | 28, # R_ARM_CALL on BL
    )

    # Elf32_Sym: (st_name, st_value, st_size, st_info, st_other, st_shndx)
    symtab = bytearray(16) # STN_UNDEF
    # sym 1: _start at .text+0 (ARM)
    symtab.extend(struct.pack("<IIIBBH", add_s(strtab, "_start"), 0, 16, (1 << 4) | 2, 0, 1))
    # sym 2: thumb_fn at .text+17 (Thumb bit 0 set!)
    symtab.extend(struct.pack("<IIIBBH", add_s(strtab, "thumb_fn"), 17, 4, (1 << 4) | 2, 0, 1))

    blob = bytearray(52) # Elf32_Ehdr
    def emit_blob(data, al=1):
        if al > 1 and len(blob) % al:
            blob.extend(b"\x00" * (al - len(blob) % al))
        off = len(blob)
        blob.extend(data)
        return off

    t_off = emit_blob(text, 4)
    r_off = emit_blob(rel_text, 4)
    sy_off = emit_blob(symtab, 4)
    st_off = emit_blob(strtab, 1)

    n_text = add_s(shstr, ".text")
    n_rel  = add_s(shstr, ".rel.text")
    n_sym  = add_s(shstr, ".symtab")
    n_str  = add_s(shstr, ".strtab")
    n_shst = add_s(shstr, ".shstrtab")
    shst_off = emit_blob(shstr, 1)

    if len(blob) % 4:
        blob.extend(b"\x00" * (4 - len(blob) % 4))
    shoff = len(blob)

    shdrs = [
        (0,      0, 0, 0, 0,        0,           0, 0, 0, 0),
        (n_text, 1, 6, 0, t_off,    len(text),   0, 0, 4, 0),
        (n_rel,  9, 0, 0, r_off,    len(rel_text), 3, 1, 4, 8),
        (n_sym,  2, 0, 0, sy_off,   len(symtab), 4, 1, 4, 16),
        (n_str,  3, 0, 0, st_off,   len(strtab), 0, 0, 1, 0),
        (n_shst, 3, 0, 0, shst_off, len(shstr),  0, 0, 1, 0),
    ]
    for s in shdrs:
        blob.extend(struct.pack("<IIIIIIIIII", *s))

    e_ident = b"\x7fELF\x01\x01\x01" + b"\x00" * 9
    ehdr = struct.pack("<16sHHIIIIIHHHHHH", e_ident, 1, 40, 1, 0, 0, shoff, 0x05000000, 52, 0, 0, 40, len(shdrs), 5)
    blob[0:52] = ehdr
    return bytes(blob)

try:
    arm_obj = build_elf32_arm()
    arm_path = os.path.join(TMP, "arm_blx.o")
    out_arm  = os.path.join(TMP, "arm_blx.elf")
    with open(arm_path, "wb") as f:
        f.write(arm_obj)
    run_ld(["--entry", "_start", "-o", out_arm, arm_path])
    elf32 = open(out_arm, "rb").read()
    e_entry = struct.unpack_from("<I", elf32, 24)[0]
    e_phoff = struct.unpack_from("<I", elf32, 28)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", elf32, 42)
    text_bytes = None
    for i in range(e_phnum):
        p_type, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
            "<IIIIIIII", elf32, e_phoff + i * e_phentsize
        )
        if p_type == 1 and p_vaddr <= e_entry < p_vaddr + p_filesz:
            foff = p_off + (e_entry - p_vaddr)
            text_bytes = elf32[foff:foff+8]
            break
    assert text_bytes is not None
    w0, w1 = struct.unpack("<II", text_bytes)
    b_ok   = (w0 & 0xFF000000) == 0xEA000000
    blx_ok = (w1 & 0xFE000000) == 0xFA000000
    if b_ok and blx_ok:
        ok(f"Bug 6: ARM32 R_ARM_CALL keeps B as B ({w0:#010x}) and converts BL to BLX ({w1:#010x})")
    else:
        fail("Bug 6", f"w0={w0:#010x} (expect 0xEA......), w1={w1:#010x} (expect 0xFA/FB......)")
except Exception as e:
    fail("Bug 6", str(e))

print(f"=== Audit Linker Regressions: {PASS} passed, {FAIL} failed ===")
sys.exit(1 if FAIL else 0)
PYEOF
